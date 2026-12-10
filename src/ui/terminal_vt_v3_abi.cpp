#include "terminal_vt_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace kova::terminal_internal {

namespace {

uint32_t crc32_bytes(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1u) ^ 0xEDB88320u) : (crc >> 1u);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

void write_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16u) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24u) & 0xFFu));
}

uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8u) |
           (static_cast<uint32_t>(p[2]) << 16u) |
           (static_cast<uint32_t>(p[3]) << 24u);
}

bool base64_decode_strict(std::string_view in, std::vector<uint8_t>& out) {
    static constexpr int8_t kLut[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    };
    out.clear();
    out.reserve((in.size() * 3u) / 4u);
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char ch : in) {
        if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t') continue;
        const int8_t v = kLut[ch];
        if (v == -2) break;
        if (v < 0) return false;
        acc = (acc << 6u) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return true;
}

size_t copy_str_to_buf(std::string_view src, char* out_buf, size_t buf_cap) {
    if (!out_buf || buf_cap == 0) return src.size();
    const size_t n = std::min(src.size(), buf_cap - 1u);
    if (n > 0) std::memcpy(out_buf, src.data(), n);
    out_buf[n] = '\0';
    return n;
}

int32_t parse_signed_i32(std::string_view sv, int32_t def_val = 0) {
    if (sv.empty()) return def_val;
    bool neg = false;
    size_t i = 0;
    if (sv[0] == '-') {
        neg = true;
        i = 1;
    } else if (sv[0] == '+') {
        i = 1;
    }
    if (i >= sv.size()) return def_val;
    int64_t val = 0;
    for (; i < sv.size(); ++i) {
        if (sv[i] < '0' || sv[i] > '9') return def_val;
        val = val * 10 + (sv[i] - '0');
        if (val > 0x7fffffffLL) break;
    }
    return static_cast<int32_t>(neg ? -val : val);
}

} // namespace

// KOV-1013: Kitty graphics APC `\x1b_G<k=v,...>;<base64>\x1b\\` streaming parser & memory-budgeted image store.
void handle_v3_apc(kova_vt_session* s, std::string_view apc_payload) {
    if (!s || apc_payload.empty() || apc_payload[0] != 'G') return;
    const std::string_view body = apc_payload.substr(1);
    const size_t semi = body.find(';');
    const std::string_view ctrl = (semi == std::string_view::npos) ? body : body.substr(0, semi);
    const std::string_view b64 = (semi == std::string_view::npos) ? std::string_view{} : body.substr(semi + 1);

    char action = s->kitty_chunk.active ? s->kitty_chunk.action : 'T';
    char delete_mode = 'a';
    uint32_t format = s->kitty_chunk.active ? s->kitty_chunk.format : 32u;
    uint32_t img_id = s->kitty_chunk.active ? s->kitty_chunk.image_id : 0u;
    uint32_t width_px = s->kitty_chunk.active ? s->kitty_chunk.width_px : 0u;
    uint32_t height_px = s->kitty_chunk.active ? s->kitty_chunk.height_px : 0u;
    uint32_t cols_span = s->kitty_chunk.active ? s->kitty_chunk.cols_span : 0u;
    uint32_t rows_span = s->kitty_chunk.active ? s->kitty_chunk.rows_span : 0u;
    int32_t z_index = s->kitty_chunk.active ? s->kitty_chunk.z_index : 0;
    int32_t more_chunks = 0;

    size_t pos = 0;
    while (pos < ctrl.size()) {
        const size_t comma = ctrl.find(',', pos);
        const std::string_view pair =
            (comma == std::string_view::npos) ? ctrl.substr(pos) : ctrl.substr(pos, comma - pos);
        if (pair.size() >= 3 && pair[1] == '=') {
            const char k = pair[0];
            const std::string_view v = pair.substr(2);
            switch (k) {
            case 'a': action = v[0]; break;
            case 'd': delete_mode = v[0]; break;
            case 'f': format = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 32))); break;
            case 'i': img_id = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 0))); break;
            case 's': width_px = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 0))); break;
            case 'v': height_px = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 0))); break;
            case 'c': cols_span = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 0))); break;
            case 'r': rows_span = static_cast<uint32_t>(std::max(0, parse_signed_i32(v, 0))); break;
            case 'z': z_index = parse_signed_i32(v, 0); break;
            case 'm': more_chunks = parse_signed_i32(v, 0); break;
            default: break;
            }
        }
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }

    // Delete command (`a=d`): reclaims GPU/image memory immediately!
    if (action == 'd') {
        s->kitty_chunk = KittyChunkAssembly{};
        if (delete_mode == 'i' || delete_mode == 'I') {
            for (auto it = s->kitty_images.begin(); it != s->kitty_images.end(); ++it) {
                if (it->image_id == img_id) {
                    const uint64_t bytes = it->rgba.size();
                    s->kitty_resident_bytes =
                        (s->kitty_resident_bytes >= bytes) ? (s->kitty_resident_bytes - bytes) : 0u;
                    s->kitty_reclaimed_bytes += bytes;
                    s->kitty_images.erase(it);
                    s->mark_all_dirty();
                    break;
                }
            }
        } else {
            for (const auto& entry : s->kitty_images) {
                s->kitty_reclaimed_bytes += entry.rgba.size();
            }
            s->kitty_images.clear();
            s->kitty_resident_bytes = 0;
            s->mark_all_dirty();
        }
        return;
    }

    // Placement-only command (`a=p`) for an already-transmitted image:
    if (action == 'p') {
        for (auto& entry : s->kitty_images) {
            if (entry.image_id == img_id) {
                entry.anchor_col = s->plane().cursor_col;
                entry.anchor_row = s->plane().cursor_row;
                if (cols_span > 0) entry.cols_span = cols_span;
                if (rows_span > 0) entry.rows_span = rows_span;
                entry.z_index = z_index;
                entry.placed = true;
                entry.generation += 1;
                s->mark_all_dirty();
                return;
            }
        }
        s->blocked_effects_count += 1;
        return;
    }

    // Transmit (`a=t`) or Transmit+Display (`a=T`): check dimension & single-image bomb budget BEFORE decoding!
    if (width_px == 0 || height_px == 0 ||
        width_px > s->kitty_budget.max_dim_px ||
        height_px > s->kitty_budget.max_dim_px) {
        s->kitty_chunk = KittyChunkAssembly{};
        s->blocked_effects_count += 1;
        return;
    }
    const uint64_t expected_rgba_bytes =
        static_cast<uint64_t>(width_px) * static_cast<uint64_t>(height_px) * 4ULL;
    if (expected_rgba_bytes > s->kitty_budget.max_single_image_bytes) {
        s->kitty_chunk = KittyChunkAssembly{};
        s->blocked_effects_count += 1;
        return;
    }

    if (!s->kitty_chunk.active) {
        s->kitty_chunk.active = true;
        s->kitty_chunk.image_id = (img_id != 0) ? img_id : (s->next_kitty_auto_id++);
        s->kitty_chunk.format = format;
        s->kitty_chunk.width_px = width_px;
        s->kitty_chunk.height_px = height_px;
        s->kitty_chunk.cols_span = cols_span;
        s->kitty_chunk.rows_span = rows_span;
        s->kitty_chunk.z_index = z_index;
        s->kitty_chunk.action = action;
        s->kitty_chunk.base64_accum.clear();
    }

    const uint64_t max_b64_len = (s->kitty_budget.max_single_image_bytes * 4ULL) / 3ULL + 64ULL;
    if (s->kitty_chunk.base64_accum.size() + b64.size() > max_b64_len) {
        s->kitty_chunk = KittyChunkAssembly{};
        s->blocked_effects_count += 1;
        return;
    }
    s->kitty_chunk.base64_accum.append(b64.data(), b64.size());

    if (more_chunks == 1) {
        return;
    }

    // Final chunk (`m=0`): decode base64 payload & validate exact pixel count!
    KittyChunkAssembly done = std::move(s->kitty_chunk);
    s->kitty_chunk = KittyChunkAssembly{};

    std::vector<uint8_t> raw_bytes;
    if (!base64_decode_strict(done.base64_accum, raw_bytes)) {
        s->blocked_effects_count += 1;
        return;
    }

    std::vector<uint8_t> rgba;
    const size_t px_count = static_cast<size_t>(done.width_px) * static_cast<size_t>(done.height_px);
    if (done.format == 32u) {
        if (raw_bytes.size() != px_count * 4u) {
            s->blocked_effects_count += 1;
            return;
        }
        rgba = std::move(raw_bytes);
    } else if (done.format == 24u) {
        if (raw_bytes.size() != px_count * 3u) {
            s->blocked_effects_count += 1;
            return;
        }
        rgba.resize(px_count * 4u);
        for (size_t i = 0; i < px_count; ++i) {
            rgba[i * 4 + 0] = raw_bytes[i * 3 + 0];
            rgba[i * 4 + 1] = raw_bytes[i * 3 + 1];
            rgba[i * 4 + 2] = raw_bytes[i * 3 + 2];
            rgba[i * 4 + 3] = 255u;
        }
    } else {
        s->blocked_effects_count += 1;
        return;
    }

    uint64_t existing_bytes = 0;
    uint64_t prev_gen = 0;
    KittyImageEntry* target_slot = nullptr;
    for (auto& existing : s->kitty_images) {
        if (existing.image_id == done.image_id) {
            existing_bytes = existing.rgba.size();
            prev_gen = existing.generation;
            target_slot = &existing;
            break;
        }
    }

    if ((s->kitty_resident_bytes - existing_bytes) + rgba.size() >
        s->kitty_budget.max_total_cache_bytes) {
        s->blocked_effects_count += 1;
        return;
    }

    KittyImageEntry entry;
    entry.image_id = done.image_id;
    entry.width_px = done.width_px;
    entry.height_px = done.height_px;
    entry.anchor_col = s->plane().cursor_col;
    entry.anchor_row = s->plane().cursor_row;
    entry.cols_span = done.cols_span > 0 ? done.cols_span : std::max<uint32_t>(1u, (done.width_px + 7u) / 8u);
    entry.rows_span = done.rows_span > 0 ? done.rows_span : std::max<uint32_t>(1u, (done.height_px + 15u) / 16u);
    entry.z_index = done.z_index;
    entry.generation = prev_gen + 1u;
    entry.placed = (done.action == 'T');
    entry.rgba = std::move(rgba);

    if (target_slot != nullptr) {
        s->kitty_resident_bytes = (s->kitty_resident_bytes - existing_bytes) + entry.rgba.size();
        s->kitty_reclaimed_bytes += existing_bytes;
        *target_slot = std::move(entry);
    } else {
        s->kitty_resident_bytes += entry.rgba.size();
        s->kitty_images.push_back(std::move(entry));
    }
    s->mark_all_dirty();
}

} // namespace kova::terminal_internal

struct kova_pty_transport {
    uint32_t kind = KOVA_TRANSPORT_KIND_LOCAL_PTY;
    uint32_t state = KOVA_TRANSPORT_STATE_CONNECTED;
    uint16_t cols = 80;
    uint16_t rows = 24;
    size_t max_tx_pending = 65536;
    uint64_t live_broker_token = 0;
    std::deque<uint8_t> tx_queue;
    std::deque<uint8_t> rx_queue;
};

struct RecordedEventItem {
    uint64_t seq = 0;
    uint64_t timestamp_ms = 0;
    uint32_t kind = KOVA_REC_EVENT_PTY_OUTPUT;
    bool redacted = false;
    std::string payload;
};

struct kova_vt_recorder {
    bool enabled = false;
    bool pty_echo_enabled = true;
    size_t max_quota_bytes = 1048576;
    size_t used_bytes = 0;
    uint64_t next_seq = 1;
    std::vector<RecordedEventItem> events;
};

struct MultiPaneEntry {
    uint32_t pane_id = 0;
    kova_vt_session_t* session = nullptr;
    kova_gpu_texture_handle_c_t texture{};
    bool visible = true;
    bool dirty_pending = true;
    uint64_t frames_rendered = 0;
};

struct kova_terminal_multipane {
    kova_gpu_device_t* shared_dev = nullptr;
    kova_glyph_atlas_t* shared_atlas = nullptr;
    std::vector<MultiPaneEntry> panes;
};

struct WorkbenchV3Pane {
    uint32_t pane_id = 0;
    uint32_t tab_id = 1;
    kova_vt_session_t* session = nullptr;
    uint32_t mirror_of_pane_id = 0;
};

struct kova_terminal_workbench_v3 {
    uint32_t active_tab_id = 1;
    uint32_t input_owner_pane_id = 0;
    std::string theme_name = "KovaDark";
    uint32_t font_px = 13;
    bool ligatures_opt_in = false;
    bool local_only = true;
    std::vector<WorkbenchV3Pane> panes;
};

extern "C" {

using namespace kova::terminal_internal;

/* ========================================================================== */
/* KOV-1012: Pluggable PtyTransport & SSH Connector / Remote Broker           */
/* ========================================================================== */

size_t kova_pty_transport_format_ssh_command(const kova_ssh_transport_spec_c_t* spec,
                                             char* out_buf,
                                             size_t buf_cap) {
    if (!spec || !spec->host || !spec->user || spec->host[0] == '\0' || spec->user[0] == '\0') {
        return 0;
    }
    const uint16_t port = spec->port > 0 ? spec->port : 22u;
    const uint16_t timeout = spec->connect_timeout_sec > 0 ? spec->connect_timeout_sec : 10u;
    const char* hk = spec->strict_host_key ? "yes" : "accept-new";
    std::string cmd = "ssh -tt -o BatchMode=yes -o StrictHostKeyChecking=";
    cmd += hk;
    cmd += " -o ConnectTimeout=" + std::to_string(timeout);
    cmd += " -p " + std::to_string(port) + " ";
    cmd += spec->user;
    cmd += "@";
    cmd += spec->host;
    if (!out_buf || buf_cap == 0) return cmd.size();
    const size_t n = std::min(cmd.size(), buf_cap - 1u);
    std::memcpy(out_buf, cmd.data(), n);
    out_buf[n] = '\0';
    return n;
}

uint32_t kova_pty_transport_classify_ssh_error(const char* stderr_utf8) {
    if (!stderr_utf8) return KOVA_TRANSPORT_STATE_DISCONNECTED;
    std::string lower(stderr_utf8);
    for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (lower.find("host key verification failed") != std::string::npos ||
        lower.find("remote host identification has changed") != std::string::npos) {
        return KOVA_TRANSPORT_STATE_HOST_KEY_FAILED;
    }
    if (lower.find("permission denied") != std::string::npos ||
        lower.find("authentication failed") != std::string::npos) {
        return KOVA_TRANSPORT_STATE_AUTH_FAILED;
    }
    return KOVA_TRANSPORT_STATE_EOF_DISCONNECTED;
}

kova_pty_transport_t* kova_pty_transport_create(uint32_t transport_kind,
                                                uint16_t cols,
                                                uint16_t rows,
                                                size_t max_tx_pending_bytes,
                                                uint64_t broker_session_token) {
    auto* tp = new kova_pty_transport();
    tp->kind = transport_kind;
    tp->state = KOVA_TRANSPORT_STATE_CONNECTED;
    tp->cols = cols > 0 ? cols : 80u;
    tp->rows = rows > 0 ? rows : 24u;
    tp->max_tx_pending = max_tx_pending_bytes > 0 ? max_tx_pending_bytes : 65536u;
    tp->live_broker_token =
        (transport_kind == KOVA_TRANSPORT_KIND_REMOTE_BROKER) ? broker_session_token : 0ULL;
    return tp;
}

void kova_pty_transport_destroy(kova_pty_transport_t* tp) {
    delete tp;
}

uint32_t kova_pty_transport_state(const kova_pty_transport_t* tp) {
    return tp ? tp->state : KOVA_TRANSPORT_STATE_DISCONNECTED;
}

bool kova_pty_transport_write(kova_pty_transport_t* tp, const uint8_t* bytes, size_t len) {
    if (!tp || (!bytes && len > 0)) return false;
    if (tp->state != KOVA_TRANSPORT_STATE_CONNECTED &&
        tp->state != KOVA_TRANSPORT_STATE_BACKPRESSURED) {
        return false;
    }
    if (tp->tx_queue.size() + len > tp->max_tx_pending) {
        tp->state = KOVA_TRANSPORT_STATE_BACKPRESSURED;
        return false;
    }
    tp->tx_queue.insert(tp->tx_queue.end(), bytes, bytes + len);
    if (tp->tx_queue.size() * 4u >= tp->max_tx_pending * 3u) {
        tp->state = KOVA_TRANSPORT_STATE_BACKPRESSURED;
    }
    return true;
}

size_t kova_pty_transport_drain_tx(kova_pty_transport_t* tp, uint8_t* out_bytes, size_t max_bytes) {
    if (!tp || !out_bytes || max_bytes == 0) return 0;
    const size_t n = std::min(max_bytes, tp->tx_queue.size());
    for (size_t i = 0; i < n; ++i) {
        out_bytes[i] = tp->tx_queue.front();
        tp->tx_queue.pop_front();
    }
    if (tp->state == KOVA_TRANSPORT_STATE_BACKPRESSURED &&
        tp->tx_queue.size() * 2u <= tp->max_tx_pending) {
        tp->state = KOVA_TRANSPORT_STATE_CONNECTED;
    }
    return n;
}

bool kova_pty_transport_inject_rx(kova_pty_transport_t* tp, const uint8_t* bytes, size_t len) {
    if (!tp || (!bytes && len > 0)) return false;
    tp->rx_queue.insert(tp->rx_queue.end(), bytes, bytes + len);
    return true;
}

size_t kova_pty_transport_pump_to_vt(kova_pty_transport_t* tp,
                                     kova_vt_session_t* vt,
                                     size_t max_bytes) {
    if (!tp || !vt || max_bytes == 0 || tp->rx_queue.empty()) return 0;
    const size_t n = std::min(max_bytes, tp->rx_queue.size());
    std::vector<uint8_t> chunk(n);
    for (size_t i = 0; i < n; ++i) {
        chunk[i] = tp->rx_queue.front();
        tp->rx_queue.pop_front();
    }
    (void)kova_vt_session_feed(vt, chunk.data(), chunk.size());
    return n;
}

bool kova_pty_transport_resize(kova_pty_transport_t* tp,
                               kova_vt_session_t* vt,
                               uint16_t new_cols,
                               uint16_t new_rows) {
    if (!tp || new_cols == 0 || new_rows == 0) return false;
    if (tp->state != KOVA_TRANSPORT_STATE_CONNECTED &&
        tp->state != KOVA_TRANSPORT_STATE_BACKPRESSURED) {
        return false;
    }
    tp->cols = new_cols;
    tp->rows = new_rows;
    return vt ? kova_vt_session_resize(vt, new_cols, new_rows) : true;
}

void kova_pty_transport_simulate_eof(kova_pty_transport_t* tp, bool broker_keeps_process_alive) {
    if (!tp) return;
    tp->state = KOVA_TRANSPORT_STATE_EOF_DISCONNECTED;
    if (!broker_keeps_process_alive || tp->kind != KOVA_TRANSPORT_KIND_REMOTE_BROKER) {
        tp->live_broker_token = 0ULL;
    }
}

void kova_pty_transport_cancel(kova_pty_transport_t* tp) {
    if (!tp) return;
    tp->state = KOVA_TRANSPORT_STATE_CANCELED;
    tp->tx_queue.clear();
}

bool kova_pty_transport_reconnect(kova_pty_transport_t* tp,
                                  uint64_t requested_broker_token,
                                  bool* out_resumed_live_process) {
    if (!tp) return false;
    if (requested_broker_token != 0ULL) {
        if (tp->kind != KOVA_TRANSPORT_KIND_REMOTE_BROKER ||
            tp->live_broker_token == 0ULL ||
            tp->live_broker_token != requested_broker_token) {
            if (out_resumed_live_process) *out_resumed_live_process = false;
            return false;
        }
        tp->state = KOVA_TRANSPORT_STATE_CONNECTED;
        if (out_resumed_live_process) *out_resumed_live_process = true;
        return true;
    }
    tp->state = KOVA_TRANSPORT_STATE_CONNECTED;
    tp->live_broker_token = 0ULL;
    if (out_resumed_live_process) *out_resumed_live_process = false;
    return true;
}

/* ========================================================================== */
/* KOV-1016: Opt-In Event Recorder & Versioned KVTS Active-First Snapshot     */
/* ========================================================================== */

kova_vt_recorder_t* kova_vt_recorder_create(size_t max_quota_bytes) {
    auto* rec = new kova_vt_recorder();
    rec->enabled = false; // Default OFF per privacy governance (KOV-1016 / KOV-1018)
    rec->pty_echo_enabled = true;
    rec->max_quota_bytes = max_quota_bytes > 0 ? max_quota_bytes : 1048576u;
    return rec;
}

void kova_vt_recorder_destroy(kova_vt_recorder_t* rec) {
    delete rec;
}

void kova_vt_recorder_set_enabled(kova_vt_recorder_t* rec, bool opt_in_enabled) {
    if (rec) rec->enabled = opt_in_enabled;
}

bool kova_vt_recorder_is_enabled(const kova_vt_recorder_t* rec) {
    return rec ? rec->enabled : false;
}

void kova_vt_recorder_set_echo_enabled(kova_vt_recorder_t* rec, bool pty_echo_enabled) {
    if (rec) rec->pty_echo_enabled = pty_echo_enabled;
}

bool kova_vt_recorder_record(kova_vt_recorder_t* rec,
                             uint64_t timestamp_ms,
                             uint32_t event_kind,
                             const uint8_t* payload,
                             size_t len) {
    if (!rec || !rec->enabled || (!payload && len > 0)) return false;
    const bool must_redact =
        !rec->pty_echo_enabled || (event_kind == KOVA_REC_EVENT_USER_INPUT);
    std::string stored = must_redact
                             ? std::string("[REDACTED]")
                             : std::string(reinterpret_cast<const char*>(payload), len);
    const size_t entry_cost = stored.size() + 24u;
    if (rec->used_bytes + entry_cost > rec->max_quota_bytes) {
        return false;
    }
    rec->used_bytes += entry_cost;
    rec->events.push_back(RecordedEventItem{
        .seq = rec->next_seq++,
        .timestamp_ms = timestamp_ms,
        .kind = event_kind,
        .redacted = must_redact,
        .payload = std::move(stored),
    });
    return true;
}

size_t kova_vt_recorder_event_count(const kova_vt_recorder_t* rec) {
    return rec ? rec->events.size() : 0u;
}

size_t kova_vt_recorder_used_bytes(const kova_vt_recorder_t* rec) {
    return rec ? rec->used_bytes : 0u;
}

size_t kova_vt_recorder_export_jsonl(const kova_vt_recorder_t* rec, char* out_buf, size_t buf_cap) {
    if (!rec) return 0;
    std::string out;
    for (const auto& ev : rec->events) {
        out += "{\"seq\":" + std::to_string(ev.seq) +
               ",\"ts\":" + std::to_string(ev.timestamp_ms) +
               ",\"kind\":" + std::to_string(ev.kind) +
               ",\"redacted\":" + (ev.redacted ? "true" : "false") +
               ",\"data\":\"";
        for (unsigned char c : ev.payload) {
            if (c == '"' || c == '\\') {
                out.push_back('\\');
                out.push_back(static_cast<char>(c));
            } else if (c >= 0x20 && c < 0x7f) {
                out.push_back(static_cast<char>(c));
            } else {
                char hex[8];
                std::snprintf(hex, sizeof(hex), "\\u%04x", static_cast<unsigned>(c));
                out += hex;
            }
        }
        out += "\"}\n";
    }
    if (!out_buf || buf_cap == 0) return out.size();
    const size_t n = std::min(out.size(), buf_cap - 1u);
    std::memcpy(out_buf, out.data(), n);
    out_buf[n] = '\0';
    return n;
}

void kova_vt_recorder_purge(kova_vt_recorder_t* rec) {
    if (!rec) return;
    rec->events.clear();
    rec->used_bytes = 0;
}

// Binary layout of KVTS v3 active-first snapshot:
// [0..4)   magic = 0x4b565453 ("KVTS")
// [4..8)   version = 3
// [8..12)  owner_uid
// [12..16) cols
// [16..20) rows
// [20..24) cursor_col
// [24..28) cursor_row
// [28..32) scrollback_rows
// [32..36) crc32 over [0..32) and [36..end)
// [36..36 + active_cells * 16) ACTIVE FRAME CELLS FIRST (active-first fast restore!)
// [36 + active_cells * 16 .. end) SCROLLBACK HISTORY CELLS (cols * 16 bytes per row, oldest->newest)
static constexpr size_t kKvtsHeaderBytes = 36u;
static constexpr size_t kKvtsCellBytes = 16u;

static void pack_cell_16(std::vector<uint8_t>& buf, const kova_vt_cell_c_t& c) {
    write_u32_le(buf, c.codepoint);
    write_u32_le(buf, c.fg_rgb);
    write_u32_le(buf, c.bg_rgb);
    const uint32_t meta = static_cast<uint32_t>(c.width) |
                          (static_cast<uint32_t>(c.attrs) << 8u) |
                          (static_cast<uint32_t>(c.reserved) << 16u);
    write_u32_le(buf, meta);
}

static kova_vt_cell_c_t unpack_cell_16(const uint8_t* p) {
    kova_vt_cell_c_t c{};
    c.codepoint = read_u32_le(p + 0);
    c.fg_rgb = read_u32_le(p + 4);
    c.bg_rgb = read_u32_le(p + 8);
    const uint32_t meta = read_u32_le(p + 12);
    c.width = static_cast<uint8_t>(meta & 0xFFu);
    c.attrs = static_cast<uint8_t>((meta >> 8u) & 0xFFu);
    c.reserved = static_cast<uint16_t>((meta >> 16u) & 0xFFFFu);
    return c;
}

size_t kova_vt_snapshot_serialize(const kova_vt_session_t* session,
                                  uint32_t owner_uid,
                                  uint8_t* out_blob,
                                  size_t buf_cap) {
    if (!session) return 0;
    const auto& pl = session->primary;
    const uint32_t sb_rows = static_cast<uint32_t>(session->scrollback.size());
    const size_t total_cells =
        static_cast<size_t>(session->cols) * (static_cast<size_t>(session->rows) + sb_rows);
    const size_t needed = kKvtsHeaderBytes + total_cells * kKvtsCellBytes;
    if (!out_blob) return needed;
    if (buf_cap < needed) return 0;

    std::vector<uint8_t> blob;
    blob.reserve(needed);
    write_u32_le(blob, KOVA_KVTS_SNAPSHOT_MAGIC);
    write_u32_le(blob, KOVA_KVTS_SNAPSHOT_VERSION);
    write_u32_le(blob, owner_uid);
    write_u32_le(blob, session->cols);
    write_u32_le(blob, session->rows);
    write_u32_le(blob, pl.cursor_col);
    write_u32_le(blob, pl.cursor_row);
    write_u32_le(blob, sb_rows);
    write_u32_le(blob, 0u); // placeholder for CRC-32

    // 1. Active frame cells FIRST!
    for (size_t i = 0; i < static_cast<size_t>(session->cols) * session->rows; ++i) {
        pack_cell_16(blob, pl.cells[i]);
    }

    // 2. Scrollback rows (oldest -> newest), padded/clamped to session->cols
    std::vector<kova_vt_cell_c_t> row_buf;
    for (const auto& sb_row : session->scrollback) {
        sb_row.materialize(row_buf);
        for (uint32_t c = 0; c < session->cols; ++c) {
            pack_cell_16(blob, c < row_buf.size() ? row_buf[c] : blank_cell());
        }
    }

    uint32_t crc = crc32_bytes(blob.data(), 32u);
    crc ^= crc32_bytes(blob.data() + kKvtsHeaderBytes, blob.size() - kKvtsHeaderBytes);
    blob[32] = static_cast<uint8_t>(crc & 0xFFu);
    blob[33] = static_cast<uint8_t>((crc >> 8u) & 0xFFu);
    blob[34] = static_cast<uint8_t>((crc >> 16u) & 0xFFu);
    blob[35] = static_cast<uint8_t>((crc >> 24u) & 0xFFu);

    std::memcpy(out_blob, blob.data(), blob.size());
    return blob.size();
}

static uint32_t validate_kvts_blob_header(const uint8_t* blob,
                                          size_t blob_len,
                                          uint32_t caller_uid,
                                          uint32_t& out_cols,
                                          uint32_t& out_rows,
                                          uint32_t& out_ccol,
                                          uint32_t& out_crow,
                                          uint32_t& out_sb_rows) {
    if (!blob) return KOVA_SNAPSHOT_ERR_INVALID_ARG;
    if (blob_len < kKvtsHeaderBytes) return KOVA_SNAPSHOT_ERR_TRUNCATED;
    const uint32_t magic = read_u32_le(blob + 0);
    if (magic != KOVA_KVTS_SNAPSHOT_MAGIC) return KOVA_SNAPSHOT_ERR_BAD_MAGIC;
    const uint32_t ver = read_u32_le(blob + 4);
    if (ver != KOVA_KVTS_SNAPSHOT_VERSION) return KOVA_SNAPSHOT_ERR_INCOMPATIBLE_VERSION;
    const uint32_t owner_uid = read_u32_le(blob + 8);
    if (owner_uid != caller_uid) return KOVA_SNAPSHOT_ERR_PERMISSION_UID;

    out_cols = read_u32_le(blob + 12);
    out_rows = read_u32_le(blob + 16);
    out_ccol = read_u32_le(blob + 20);
    out_crow = read_u32_le(blob + 24);
    out_sb_rows = read_u32_le(blob + 28);
    if (out_cols == 0 || out_rows == 0) return KOVA_SNAPSHOT_ERR_TRUNCATED;

    const size_t total_cells =
        static_cast<size_t>(out_cols) * (static_cast<size_t>(out_rows) + out_sb_rows);
    const size_t expected_len = kKvtsHeaderBytes + total_cells * kKvtsCellBytes;
    if (blob_len < expected_len) return KOVA_SNAPSHOT_ERR_TRUNCATED;

    const uint32_t stored_crc = read_u32_le(blob + 32);
    uint32_t actual_crc = crc32_bytes(blob, 32u);
    actual_crc ^= crc32_bytes(blob + kKvtsHeaderBytes, expected_len - kKvtsHeaderBytes);
    if (stored_crc != actual_crc) return KOVA_SNAPSHOT_ERR_CHECKSUM;
    return KOVA_SNAPSHOT_OK;
}

uint32_t kova_vt_snapshot_restore_active_first(const uint8_t* blob,
                                               size_t blob_len,
                                               uint32_t caller_uid,
                                               bool attach_live_broker_process,
                                               kova_vt_session_t* target_session,
                                               kova_snapshot_restore_info_c_t* out_info) {
    if (!target_session) return KOVA_SNAPSHOT_ERR_INVALID_ARG;
    uint32_t cols = 0, rows = 0, ccol = 0, crow = 0, sb_rows = 0;
    const uint32_t st =
        validate_kvts_blob_header(blob, blob_len, caller_uid, cols, rows, ccol, crow, sb_rows);
    if (st != KOVA_SNAPSHOT_OK) return st;

    target_session->cols = cols;
    target_session->rows = rows;
    target_session->use_alternate = false;
    target_session->primary.init(cols, rows, target_session->next_logical_line_id);
    target_session->alternate.init(cols, rows, target_session->next_logical_line_id);
    target_session->dirty_rows.assign(rows, 1);
    target_session->row_generations.assign(rows, 1);
    target_session->scrollback.clear();
    target_session->scrollback_active_bytes = 0;
    target_session->scrollback_compressed_lines = 0;

    const size_t active_cells = static_cast<size_t>(cols) * rows;
    const uint8_t* ptr = blob + kKvtsHeaderBytes;
    for (size_t i = 0; i < active_cells; ++i) {
        target_session->primary.cells[i] = unpack_cell_16(ptr + i * kKvtsCellBytes);
    }
    target_session->primary.cursor_col = std::min(ccol, cols - 1u);
    target_session->primary.cursor_row = std::min(crow, rows - 1u);
    target_session->frame_generation += 1;

    if (out_info) {
        out_info->active_frame_restored = true;
        out_info->has_live_broker_process = attach_live_broker_process;
        out_info->total_scrollback_rows = sb_rows;
        out_info->restored_scrollback_rows = 0;
    }
    return KOVA_SNAPSHOT_OK;
}

uint32_t kova_vt_snapshot_restore_history_chunk(const uint8_t* blob,
                                                size_t blob_len,
                                                uint32_t caller_uid,
                                                uint32_t start_history_row,
                                                uint32_t max_rows,
                                                kova_vt_session_t* target_session,
                                                uint32_t* out_rows_loaded) {
    if (!target_session) return KOVA_SNAPSHOT_ERR_INVALID_ARG;
    uint32_t cols = 0, rows = 0, ccol = 0, crow = 0, sb_rows = 0;
    const uint32_t st =
        validate_kvts_blob_header(blob, blob_len, caller_uid, cols, rows, ccol, crow, sb_rows);
    if (st != KOVA_SNAPSHOT_OK) return st;

    const size_t active_bytes = static_cast<size_t>(cols) * rows * kKvtsCellBytes;
    const uint8_t* sb_base = blob + kKvtsHeaderBytes + active_bytes;
    const uint32_t end_row =
        (start_history_row >= sb_rows)
            ? sb_rows
            : std::min<uint32_t>(sb_rows, start_history_row + max_rows);
    uint32_t loaded = 0;
    for (uint32_t r = start_history_row; r < end_row; ++r) {
        ScrollbackRow srow;
        srow.logical_line_id = target_session->next_logical_line_id++;
        srow.cols = cols;
        srow.raw_cells.resize(cols);
        const uint8_t* rptr = sb_base + static_cast<size_t>(r) * cols * kKvtsCellBytes;
        for (uint32_t c = 0; c < cols; ++c) {
            srow.raw_cells[c] = unpack_cell_16(rptr + static_cast<size_t>(c) * kKvtsCellBytes);
        }
        target_session->scrollback_active_bytes += srow.resident_bytes();
        target_session->scrollback.push_back(std::move(srow));
        ++loaded;
    }
    if (out_rows_loaded) *out_rows_loaded = loaded;
    return KOVA_SNAPSHOT_OK;
}

/* ========================================================================== */
/* KOV-1013: Kitty Graphics Budget, Partial Update & 6-Layer Z-Order Render   */
/* ========================================================================== */

void kova_vt_session_set_kitty_budget(kova_vt_session_t* session,
                                      const kova_kitty_budget_c_t* budget) {
    if (!session || !budget) return;
    session->kitty_budget = *budget;
}

size_t kova_vt_session_kitty_image_count(const kova_vt_session_t* session) {
    return session ? session->kitty_images.size() : 0u;
}

uint64_t kova_vt_session_kitty_resident_bytes(const kova_vt_session_t* session) {
    return session ? session->kitty_resident_bytes : 0ULL;
}

uint64_t kova_vt_session_kitty_reclaimed_bytes(const kova_vt_session_t* session) {
    return session ? session->kitty_reclaimed_bytes : 0ULL;
}

bool kova_vt_session_kitty_get_image(const kova_vt_session_t* session,
                                     uint32_t image_id,
                                     kova_kitty_image_info_c_t* out_info) {
    if (!session || !out_info) return false;
    for (const auto& e : session->kitty_images) {
        if (e.image_id == image_id) {
            *out_info = kova_kitty_image_info_c_t{
                .image_id = e.image_id,
                .width_px = e.width_px,
                .height_px = e.height_px,
                .anchor_col = e.anchor_col,
                .anchor_row = e.anchor_row,
                .cols_span = e.cols_span,
                .rows_span = e.rows_span,
                .z_index = e.z_index,
                .generation = e.generation,
            };
            return true;
        }
    }
    return false;
}

bool kova_vt_session_kitty_update_subrect(kova_vt_session_t* session,
                                          uint32_t image_id,
                                          uint32_t x,
                                          uint32_t y,
                                          uint32_t w,
                                          uint32_t h,
                                          const uint8_t* rgba_patch,
                                          size_t rgba_len) {
    if (!session || !rgba_patch || w == 0 || h == 0) return false;
    if (rgba_len < static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) return false;
    for (auto& e : session->kitty_images) {
        if (e.image_id == image_id) {
            if (x + w > e.width_px || y + h > e.height_px) return false;
            for (uint32_t row = 0; row < h; ++row) {
                const size_t dst_off =
                    (static_cast<size_t>(y + row) * e.width_px + x) * 4u;
                const size_t src_off = static_cast<size_t>(row) * w * 4u;
                std::memcpy(e.rgba.data() + dst_off, rgba_patch + src_off,
                            static_cast<size_t>(w) * 4u);
            }
            e.generation += 1;
            session->mark_all_dirty();
            return true;
        }
    }
    return false;
}

bool kova_terminal_render_v3_layers_to_texture(
    kova_gpu_device_t* dev,
    kova_gpu_texture_handle_c_t target_tex,
    kova_glyph_atlas_t* shared_atlas,
    kova_vt_session_t* session,
    const kova_terminal_render_opts_c_t* opts,
    bool opt_in_ligatures,
    kova_terminal_v3_layer_stats_c_t* out_stats) {
    if (!dev || !shared_atlas || !session) return false;
    const float cw = (opts && opts->cell_width_px > 1.0f) ? opts->cell_width_px : 8.0f;
    const float ch = (opts && opts->cell_height_px > 1.0f) ? opts->cell_height_px : 16.0f;
    const float font_px = (opts && opts->font_size_px > 1.0f) ? opts->font_size_px : 13.0f;
    const float pad = (opts && opts->padding_px >= 0.0f) ? opts->padding_px : 4.0f;

    if (!kova_gpu_clear_texture(dev, target_tex, {13, 17, 23, 255})) return false;
    kova_terminal_v3_layer_stats_c_t st{};
    std::vector<kova_vt_cell_c_t> row_cells(session->cols);

    // Layer 1: Cell backgrounds
    for (uint32_t r = 0; r < session->rows; ++r) {
        if (!kova_vt_session_read_row(session, r, row_cells.data(), row_cells.size())) continue;
        const float y0 = pad + static_cast<float>(r) * ch;
        for (uint32_t c = 0; c < session->cols; ++c) {
            const auto& cell = row_cells[c];
            const bool rev = (cell.attrs & KOVA_VT_ATTR_REVERSE) != 0;
            const uint32_t eff_bg = rev ? cell.fg_rgb : cell.bg_rgb;
            if (eff_bg != kDefaultBgRgb) {
                const kova_ui_rgba_c_t col{
                    static_cast<uint8_t>((eff_bg >> 16) & 0xffu),
                    static_cast<uint8_t>((eff_bg >> 8) & 0xffu),
                    static_cast<uint8_t>(eff_bg & 0xffu),
                    255,
                };
                (void)kova_render_2d_fill_rounded_rect(
                    dev, target_tex, {pad + static_cast<float>(c) * cw, y0, cw, ch}, 0.0f, col);
                ++st.bg_draws;
            }
        }
    }

    // Layer 2: Inline Kitty images UNDER text (`z_index < 0`)
    for (const auto& img : session->kitty_images) {
        if (!img.placed || img.z_index >= 0) continue;
        const kova_ui_rect_c_t dst{
            pad + static_cast<float>(img.anchor_col) * cw,
            pad + static_cast<float>(img.anchor_row) * ch,
            static_cast<float>(img.cols_span) * cw,
            static_cast<float>(img.rows_span) * ch,
        };
        if (kova_render_2d_blit_rgba_image(
                dev, target_tex, dst, img.rgba.data(), img.width_px, img.height_px)) {
            ++st.under_text_image_draws;
        }
    }

    // Layer 3: Text, CJK wide, Emoji, and opt-in programming ligatures preserving exact cell advance
    for (uint32_t r = 0; r < session->rows; ++r) {
        if (!kova_vt_session_read_row(session, r, row_cells.data(), row_cells.size())) continue;
        const float y0 = pad + static_cast<float>(r) * ch;
        for (uint32_t c = 0; c < session->cols; ++c) {
            const auto& cell = row_cells[c];
            if ((cell.attrs & KOVA_VT_ATTR_WIDE_CONT) != 0 || cell.codepoint <= 32) continue;

            const bool rev = (cell.attrs & KOVA_VT_ATTR_REVERSE) != 0;
            const uint32_t eff_fg = rev ? cell.bg_rgb : cell.fg_rgb;
            const kova_ui_rgba_c_t fg_col{
                static_cast<uint8_t>((eff_fg >> 16) & 0xffu),
                static_cast<uint8_t>((eff_fg >> 8) & 0xffu),
                static_cast<uint8_t>(eff_fg & 0xffu),
                255,
            };

            // Opt-in programming ligature (`->`, `=>`, `==`) shaped as a 2-cell run while locking
            // the next column advance strictly to `c + 2`!
            if (opt_in_ligatures && c + 1 < session->cols &&
                ((cell.codepoint == '-' && row_cells[c + 1].codepoint == '>') ||
                 (cell.codepoint == '=' && row_cells[c + 1].codepoint == '>') ||
                 (cell.codepoint == '=' && row_cells[c + 1].codepoint == '='))) {
                char lig_utf8[3] = {static_cast<char>(cell.codepoint),
                                    static_cast<char>(row_cells[c + 1].codepoint), '\0'};
                (void)kova_render_2d_draw_glyph_run(
                    dev, target_tex, shared_atlas, "monospace", font_px,
                    pad + static_cast<float>(c) * cw, y0 + ch * 0.78f,
                    lig_utf8, 2u, fg_col);
                ++st.glyph_draws;
                ++c; // Preserves exact 2-column monospace grid alignment!
                continue;
            }

            char utf8[5]{};
            size_t ulen = 0;
            encode_utf8_cp(cell.codepoint, utf8, ulen);
            (void)kova_render_2d_draw_glyph_run(
                dev, target_tex, shared_atlas, "monospace", font_px,
                pad + static_cast<float>(c) * cw, y0 + ch * 0.78f,
                utf8, ulen, fg_col);
            ++st.glyph_draws;
        }
    }

    // Layer 4: Inline Kitty images ABOVE text (`z_index >= 0`)
    for (const auto& img : session->kitty_images) {
        if (!img.placed || img.z_index < 0) continue;
        const kova_ui_rect_c_t dst{
            pad + static_cast<float>(img.anchor_col) * cw,
            pad + static_cast<float>(img.anchor_row) * ch,
            static_cast<float>(img.cols_span) * cw,
            static_cast<float>(img.rows_span) * ch,
        };
        if (kova_render_2d_blit_rgba_image(
                dev, target_tex, dst, img.rgba.data(), img.width_px, img.height_px)) {
            ++st.above_text_image_draws;
        }
    }

    // Layer 5: Selection overlay
    if (opts && opts->sel_start_row >= 0 && opts->sel_end_row >= opts->sel_start_row) {
        for (int ir = opts->sel_start_row;
             ir <= std::min(static_cast<int>(session->rows) - 1, opts->sel_end_row);
             ++ir) {
            const int sc = (ir == opts->sel_start_row) ? std::max(0, opts->sel_start_col) : 0;
            const int ec = (ir == opts->sel_end_row)
                               ? std::min(static_cast<int>(session->cols), opts->sel_end_col)
                               : static_cast<int>(session->cols);
            if (ec > sc) {
                (void)kova_render_2d_fill_rounded_rect(
                    dev, target_tex,
                    {pad + static_cast<float>(sc) * cw,
                     pad + static_cast<float>(ir) * ch,
                     static_cast<float>(ec - sc) * cw,
                     ch},
                    0.0f, {56, 139, 253, 96});
                ++st.selection_draws;
            }
        }
    }

    // Layer 6: Top-most cursor caret
    kova_vt_state_snapshot_c_t snap{};
    if (kova_vt_session_snapshot_state(session, &snap) && snap.cursor_visible) {
        (void)kova_render_2d_fill_rounded_rect(
            dev, target_tex,
            {pad + static_cast<float>(snap.cursor_col) * cw,
             pad + static_cast<float>(snap.cursor_row) * ch,
             cw, ch},
            1.0f, {241, 250, 140, 180});
        ++st.cursor_draws;
    }

    kova_vt_session_clear_dirty(session);
    if (out_stats) *out_stats = st;
    return true;
}

/* ========================================================================== */
/* KOV-1017: Multi-Pane Shared GPU/Atlas Scheduler & Embed Capability Matrix  */
/* ========================================================================== */

bool kova_terminal_query_embed_profile(uint32_t target_kind,
                                       kova_terminal_embed_profile_c_t* out_profile) {
    if (!out_profile) return false;
    switch (target_kind) {
    case KOVA_EMBED_DESKTOP_NATIVE_GPU:
        *out_profile = {target_kind, true, true, true, true, false};
        return true;
    case KOVA_EMBED_BROWSER_WASM_WEBGPU:
        // Browser target NEVER links desktop native binaries or spawns local OS PTY!
        *out_profile = {target_kind, false, false, true, true, false};
        return true;
    case KOVA_EMBED_BROWSER_WASM_CANVAS2D:
        *out_profile = {target_kind, false, false, true, false, false};
        return true;
    case KOVA_EMBED_MOBILE_IOS_TOUCH_IME:
    case KOVA_EMBED_MOBILE_ANDROID_TOUCH_IME:
        *out_profile = {target_kind, false, false, true, true, true};
        return true;
    default:
        return false;
    }
}

kova_terminal_multipane_t* kova_terminal_multipane_create(kova_gpu_device_t* shared_dev,
                                                          kova_glyph_atlas_t* shared_atlas) {
    if (!shared_dev || !shared_atlas) return nullptr;
    auto* mp = new kova_terminal_multipane();
    mp->shared_dev = shared_dev;
    mp->shared_atlas = shared_atlas;
    return mp;
}

void kova_terminal_multipane_destroy(kova_terminal_multipane_t* mp) {
    delete mp;
}

bool kova_terminal_multipane_add_pane(kova_terminal_multipane_t* mp,
                                      uint32_t pane_id,
                                      kova_vt_session_t* session,
                                      kova_gpu_texture_handle_c_t pane_tex,
                                      bool visible) {
    if (!mp || !session || pane_id == 0) return false;
    mp->panes.push_back(MultiPaneEntry{
        .pane_id = pane_id,
        .session = session,
        .texture = pane_tex,
        .visible = visible,
        .dirty_pending = true,
        .frames_rendered = 0,
    });
    return true;
}

bool kova_terminal_multipane_set_visible(kova_terminal_multipane_t* mp,
                                         uint32_t pane_id,
                                         bool visible) {
    if (!mp) return false;
    for (auto& p : mp->panes) {
        if (p.pane_id == pane_id) {
            p.visible = visible;
            if (visible) {
                p.dirty_pending = true;
                p.session->mark_all_dirty();
            }
            return true;
        }
    }
    return false;
}

bool kova_terminal_multipane_feed_pane(kova_terminal_multipane_t* mp,
                                       uint32_t pane_id,
                                       const uint8_t* bytes,
                                       size_t len) {
    if (!mp || (!bytes && len > 0)) return false;
    for (auto& p : mp->panes) {
        if (p.pane_id == pane_id) {
            const bool ok = kova_vt_session_feed(p.session, bytes, len);
            if (ok && len > 0) p.dirty_pending = true;
            return ok;
        }
    }
    return false;
}

uint32_t kova_terminal_multipane_render_visible(kova_terminal_multipane_t* mp,
                                                const kova_terminal_render_opts_c_t* opts) {
    if (!mp) return 0;
    uint32_t painted = 0;
    for (auto& p : mp->panes) {
        // Hidden panes keep consuming PTY data without issuing ANY GPU frame draws!
        if (!p.visible || !p.dirty_pending) continue;
        kova_terminal_v3_layer_stats_c_t st{};
        if (kova_terminal_render_v3_layers_to_texture(
                mp->shared_dev, p.texture, mp->shared_atlas, p.session, opts, false, &st)) {
            p.dirty_pending = false;
            p.frames_rendered += 1;
            ++painted;
        }
    }
    return painted;
}

uint64_t kova_terminal_multipane_pane_frames(const kova_terminal_multipane_t* mp,
                                             uint32_t pane_id) {
    if (!mp) return 0;
    for (const auto& p : mp->panes) {
        if (p.pane_id == pane_id) return p.frames_rendered;
    }
    return 0;
}

/* ========================================================================== */
/* KOV-1014 & KOV-1018: 4-Pane Split Workbench, Settings & Block Export/Rerun */
/* ========================================================================== */

kova_terminal_workbench_v3_t* kova_terminal_workbench_v3_create(void) {
    return new kova_terminal_workbench_v3();
}

void kova_terminal_workbench_v3_destroy(kova_terminal_workbench_v3_t* wb) {
    delete wb;
}

bool kova_terminal_workbench_v3_open_pane(kova_terminal_workbench_v3_t* wb,
                                          uint32_t pane_id,
                                          uint32_t tab_id,
                                          kova_vt_session_t* session,
                                          uint32_t mirror_of_pane_id) {
    if (!wb || !session || pane_id == 0 || tab_id == 0) return false;
    wb->panes.push_back(WorkbenchV3Pane{
        .pane_id = pane_id,
        .tab_id = tab_id,
        .session = session,
        .mirror_of_pane_id = mirror_of_pane_id,
    });
    if (wb->input_owner_pane_id == 0 && tab_id == wb->active_tab_id) {
        wb->input_owner_pane_id = pane_id;
    }
    return true;
}

bool kova_terminal_workbench_v3_focus_pane(kova_terminal_workbench_v3_t* wb, uint32_t pane_id) {
    if (!wb) return false;
    for (const auto& p : wb->panes) {
        if (p.pane_id == pane_id) {
            wb->active_tab_id = p.tab_id;
            wb->input_owner_pane_id = pane_id;
            return true;
        }
    }
    return false;
}

bool kova_terminal_workbench_v3_switch_tab(kova_terminal_workbench_v3_t* wb, uint32_t tab_id) {
    if (!wb) return false;
    for (const auto& p : wb->panes) {
        if (p.tab_id == tab_id) {
            wb->active_tab_id = tab_id;
            wb->input_owner_pane_id = p.pane_id;
            return true;
        }
    }
    return false;
}

uint32_t kova_terminal_workbench_v3_input_owner_pane(const kova_terminal_workbench_v3_t* wb) {
    return wb ? wb->input_owner_pane_id : 0u;
}

uint32_t kova_terminal_workbench_v3_pane_count_in_tab(const kova_terminal_workbench_v3_t* wb,
                                                      uint32_t tab_id) {
    if (!wb) return 0u;
    uint32_t n = 0;
    for (const auto& p : wb->panes) {
        if (p.tab_id == tab_id) ++n;
    }
    return n;
}

bool kova_terminal_workbench_v3_send_input_to_owner(kova_terminal_workbench_v3_t* wb,
                                                    const uint8_t* bytes,
                                                    size_t len) {
    if (!wb || wb->input_owner_pane_id == 0 || (!bytes && len > 0)) return false;
    for (const auto& p : wb->panes) {
        if (p.pane_id == wb->input_owner_pane_id) {
            return kova_vt_session_feed(p.session, bytes, len);
        }
    }
    return false;
}

size_t kova_terminal_workbench_v3_save_settings(const kova_terminal_workbench_v3_t* wb,
                                                const char* theme_name,
                                                uint32_t font_px,
                                                bool ligatures_opt_in,
                                                char* out_buf,
                                                size_t buf_cap) {
    if (!wb) return 0;
    const std::string t = (theme_name && theme_name[0] != '\0') ? theme_name : wb->theme_name;
    const uint32_t fpx = font_px > 0 ? font_px : wb->font_px;
    const std::string s = "theme=" + t +
                          ";font_px=" + std::to_string(fpx) +
                          ";ligatures=" + (ligatures_opt_in ? "1" : "0") +
                          ";local_only=" + (wb->local_only ? "1" : "0");
    return copy_str_to_buf(s, out_buf, buf_cap);
}

bool kova_terminal_workbench_v3_load_settings(kova_terminal_workbench_v3_t* wb,
                                              const char* serialized,
                                              char* out_theme_buf,
                                              size_t theme_cap,
                                              uint32_t* out_font_px,
                                              bool* out_ligatures,
                                              bool* out_local_only) {
    if (!wb || !serialized) return false;
    std::string_view sv(serialized);
    size_t pos = 0;
    bool saw_theme = false;
    while (pos < sv.size()) {
        const size_t semi = sv.find(';', pos);
        const std::string_view kv =
            (semi == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, semi - pos);
        const size_t eq = kv.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view k = kv.substr(0, eq);
            const std::string_view v = kv.substr(eq + 1);
            if (k == "theme" && !v.empty()) {
                wb->theme_name.assign(v);
                saw_theme = true;
            } else if (k == "font_px") {
                wb->font_px = static_cast<uint32_t>(std::max(6, parse_signed_i32(v, 13)));
            } else if (k == "ligatures") {
                wb->ligatures_opt_in = (v == "1" || v == "true");
            } else if (k == "local_only") {
                wb->local_only = (v == "1" || v == "true");
            }
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    if (!saw_theme) return false;
    if (out_theme_buf && theme_cap > 0) {
        (void)copy_str_to_buf(wb->theme_name, out_theme_buf, theme_cap);
    }
    if (out_font_px) *out_font_px = wb->font_px;
    if (out_ligatures) *out_ligatures = wb->ligatures_opt_in;
    if (out_local_only) *out_local_only = wb->local_only;
    return true;
}

bool kova_vt_session_annotate_block(kova_vt_session_t* session,
                                    uint64_t block_id,
                                    const char* utf8_note) {
    if (!session || !utf8_note) return false;
    for (auto& b : session->blocks) {
        if (b.block_id == block_id) {
            b.annotation_note = utf8_note;
            return true;
        }
    }
    return false;
}

size_t kova_vt_session_export_block_markdown(const kova_vt_session_t* session,
                                             uint64_t block_id,
                                             const char* host_label,
                                             char* out_buf,
                                             size_t buf_cap) {
    if (!session) return 0;
    for (const auto& b : session->blocks) {
        if (b.block_id == block_id) {
            const std::string host = (host_label && host_label[0] != '\0') ? host_label : "local";
            std::string md = "### Block #" + std::to_string(b.block_id) + " · `" + host + ":" +
                             b.cwd + "` (exit " + std::to_string(b.exit_code) + ", " +
                             std::to_string(b.duration_ms) + "ms)\n";
            if (!b.annotation_note.empty()) {
                md += "> Note: " + b.annotation_note + "\n";
            }
            md += "```sh\n" + b.command_line + "\n```\n";
            return copy_str_to_buf(md, out_buf, buf_cap);
        }
    }
    return 0;
}

size_t kova_vt_session_build_explicit_block_rerun(const kova_vt_session_t* session,
                                                  uint64_t block_id,
                                                  bool user_explicitly_confirmed,
                                                  bool pty_echo_enabled,
                                                  char* out_buf,
                                                  size_t buf_cap) {
    if (!session || !user_explicitly_confirmed || !pty_echo_enabled || session->use_alternate) {
        return 0;
    }
    for (const auto& b : session->blocks) {
        if (b.block_id == block_id && !b.command_line.empty()) {
            const std::string cmd = b.command_line + "\n";
            return copy_str_to_buf(cmd, out_buf, buf_cap);
        }
    }
    return 0;
}

} // extern "C"
