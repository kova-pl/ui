#include "kova/dev/cdp_screencast.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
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

std::string json_quote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    append_json_escaped(out, s);
    return out;
}

double now_unix_seconds() {
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
    return static_cast<double>(us) / 1'000'000.0;
}

} // namespace

CdpScreencastManager::CdpScreencastManager(DevSession& session,
                                           CdpRouter& router,
                                           CdpNativeCaptureManager& capture)
    : session_(session), router_(router), capture_(capture) {
    router_.register_session_detach_listener(
        [this](std::string_view sid, std::string_view /*tid*/) {
            this->stop_session_stream(sid);
        });
}

void CdpScreencastManager::stop_session_stream(std::string_view cdp_session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = streams_.find(std::string(cdp_session_id));
    if (it != streams_.end()) {
        it->second.active = false;
        it->second.unacked_frame_ids.clear();
        it->second.coalesced_dirty_pending = false;
    }
}

size_t CdpScreencastManager::active_stream_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    size_t n = 0;
    for (const auto& [_, s] : streams_) {
        if (s.active) ++n;
    }
    return n;
}

ScreencastMetrics CdpScreencastManager::session_metrics(
    std::string_view cdp_session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = streams_.find(std::string(cdp_session_id));
    if (it == streams_.end()) return {};
    const auto& s = it->second;
    return ScreencastMetrics{
        .active = s.active,
        .max_unacked_frames = s.max_unacked_frames,
        .every_nth_frame = s.every_nth_frame,
        .unacked_count = s.unacked_frame_ids.size(),
        .coalesced_dirty_pending = s.coalesced_dirty_pending,
        .frames_emitted = s.frames_emitted,
        .frames_acked = s.frames_acked,
        .unchanged_skips = s.unchanged_skips,
        .backpressure_coalesced = s.backpressure_coalesced,
        .last_damage_x = s.last_damage_x,
        .last_damage_y = s.last_damage_y,
        .last_damage_width = s.last_damage_width,
        .last_damage_height = s.last_damage_height,
        .last_rgba_sha256 = s.last_emitted_rgba_sha256,
    };
}

bool CdpScreencastManager::try_sample_stream_locked(
    DevHostProcess& proc,
    StreamRecord& stream,
    bool force_initial,
    std::vector<CdpOutboundEvent>& out_events,
    int* out_err_code,
    std::string* out_err_msg) {
    if (!stream.active) return true;

    const bool window_full = stream.unacked_frame_ids.size() >= stream.max_unacked_frames;
    if (window_full && stream.every_nth_frame == 1) {
        // Keep the newest host revision pending until an ACK frees a slot.
        // Slower sampling cadences still count actual pixel changes.
        if (stream.last_observed_host_frame != proc.frame_id()) {
            stream.last_observed_host_frame = proc.frame_id();
            stream.coalesced_dirty_pending = true;
            stream.backpressure_coalesced += 1;
        }
        return true;
    }

    const double vw = static_cast<double>(
        proc.config().window_width > 0 ? proc.config().window_width : 720);
    const double vh = static_cast<double>(
        proc.config().window_height > 0 ? proc.config().window_height : 520);

    CaptureClipSpec clip;
    if (stream.max_width > 0 && stream.max_height > 0) {
        const double sx = static_cast<double>(stream.max_width) / vw;
        const double sy = static_cast<double>(stream.max_height) / vh;
        const double scale = std::min(1.0, std::min(sx, sy));
        if (scale < 0.9999) {
            clip.has_clip = true;
            clip.x = 0.0;
            clip.y = 0.0;
            clip.width = vw;
            clip.height = vh;
            clip.scale = scale;
        }
    }

    const auto frame =
        capture_.capture_target_frame(proc, stream.target_id, stream.cdp_session_id, clip);
    if (!frame.ok) {
        if (out_err_code) *out_err_code = frame.cdp_error_code;
        if (out_err_msg) *out_err_msg = frame.error_code + ": " + frame.diagnostic;
        return false;
    }

    stream.last_observed_host_frame = proc.frame_id();
    const bool changed = (frame.rgba_sha256 != stream.last_emitted_rgba_sha256);
    if (!force_initial && !changed) {
        stream.coalesced_dirty_pending = false;
        stream.unchanged_skips += 1;
        return true;
    }

    if (changed) {
        stream.change_seq += 1;
        stream.last_damage_x = frame.damage_x;
        stream.last_damage_y = frame.damage_y;
        stream.last_damage_width = frame.damage_width;
        stream.last_damage_height = frame.damage_height;
    }

    if (!force_initial && stream.every_nth_frame > 1 &&
        (stream.change_seq % stream.every_nth_frame) != 0) {
        return true;
    }

    // Bounded backpressure: never allow unbounded unacked frames in flight!
    if (window_full) {
        stream.coalesced_dirty_pending = true;
        stream.backpressure_coalesced += 1;
        return true;
    }

    const int64_t fseq = next_screencast_frame_seq_++;
    stream.unacked_frame_ids.insert(fseq);
    stream.coalesced_dirty_pending = false;
    stream.last_emitted_rgba_sha256 = frame.rgba_sha256;
    stream.frames_emitted += 1;

    const auto snap = proc.app_snapshot(stream.target_id);
    char ts_buf[48];
    std::snprintf(ts_buf, sizeof(ts_buf), "%.6f", now_unix_seconds());

    // Standard CDP Page.screencastFrame payload: {data, metadata, sessionId}
    std::string params = "{";
    params += "\"data\":" + json_quote(frame.base64_png);
    params += ",\"metadata\":{";
    params += "\"offsetTop\":0";
    params += ",\"pageScaleFactor\":1";
    params += ",\"deviceWidth\":" + std::to_string(frame.encoded_width);
    params += ",\"deviceHeight\":" + std::to_string(frame.encoded_height);
    params += ",\"scrollOffsetX\":0";
    params += ",\"scrollOffsetY\":" + std::to_string(static_cast<int>(std::round(snap.scroll_y)));
    params += ",\"timestamp\":" + std::string(ts_buf);
    params += "}";
    params += ",\"sessionId\":" + std::to_string(fseq);
    params += "}";

    out_events.push_back(CdpOutboundEvent{
        .client_id = stream.client_id,
        .json_payload = format_cdp_session_event("Page.screencastFrame", stream.cdp_session_id, params),
    });
    return true;
}

std::vector<CdpOutboundEvent> CdpScreencastManager::pump_all_active_streams() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<CdpOutboundEvent> events;
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) return events;

    for (auto& [_, stream] : streams_) {
        if (stream.active) {
            (void)try_sample_stream_locked(*proc, stream, false, events);
        }
    }
    return events;
}

CdpDomainHandlerResult CdpScreencastManager::handle_page_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method != "Page.startScreencast" && ctx.method != "Page.stopScreencast" &&
        ctx.method != "Page.screencastFrameAck") {
        return {.handled = false};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrStaleTargetOrSession,
                .error_message = "STALE_TARGET_OR_SESSION: no active process"};
    }

    if (ctx.method == "Page.startScreencast") {
        const std::string fmt = ctx.params.at("format").text("png");
        if (fmt != "png") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "CAPABILITY_UNSUPPORTED: only format=png supported"};
        }

        auto& s = streams_[ctx.cdp_session_id];
        s.cdp_session_id = ctx.cdp_session_id;
        s.client_id = ctx.client_id;
        s.target_id = ctx.target_id;
        s.active = true;
        s.max_width = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("maxWidth").number<int64_t>().value_or(0)));
        s.max_height = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("maxHeight").number<int64_t>().value_or(0)));
        s.every_nth_frame = static_cast<uint32_t>(
            std::max<int64_t>(1, ctx.params.at("everyNthFrame").number<int64_t>().value_or(1)));
        s.max_unacked_frames = static_cast<uint32_t>(std::clamp<int64_t>(
            ctx.params.at("maxUnackedFrames").number<int64_t>().value_or(2), 1, 8));
        s.unacked_frame_ids.clear();
        s.coalesced_dirty_pending = false;
        s.last_emitted_rgba_sha256.clear();

        CdpDomainHandlerResult res{.handled = true, .ok = true, .result_json = "{}"};
        int err_code = 0;
        std::string err_msg;
        if (!try_sample_stream_locked(*proc, s, true, res.events, &err_code, &err_msg)) {
            s.active = false;
            return {.handled = true, .ok = false, .error_code = err_code, .error_message = err_msg};
        }
        return res;
    }

    if (ctx.method == "Page.stopScreencast") {
        auto it = streams_.find(ctx.cdp_session_id);
        if (it != streams_.end()) {
            it->second.active = false;
            it->second.unacked_frame_ids.clear();
            it->second.coalesced_dirty_pending = false;
        }
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    // Page.screencastFrameAck
    const int64_t ack_seq = ctx.params.at("sessionId").number<int64_t>().value_or(0);
    if (ack_seq <= 0) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrInvalidRequest,
                .error_message = "INVALID_REQUEST: integer params.sessionId required"};
    }
    CdpDomainHandlerResult res{.handled = true, .ok = true, .result_json = "{}"};
    auto it = streams_.find(ctx.cdp_session_id);
    if (it != streams_.end() && it->second.active) {
        auto& s = it->second;
        if (s.unacked_frame_ids.erase(ack_seq) > 0) {
            s.frames_acked += 1;
        }
        // If frames were coalesced under backpressure and a slot opened up, immediately emit latest state!
        if (s.coalesced_dirty_pending && s.unacked_frame_ids.size() < s.max_unacked_frames) {
            (void)try_sample_stream_locked(*proc, s, false, res.events);
        }
    }
    return res;
}

CdpDomainHandlerResult CdpScreencastManager::handle_kovadev_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.pumpScreencast") {
        std::lock_guard<std::mutex> lock(mutex_);
        CdpDomainHandlerResult res{.handled = true, .ok = true};
        auto* proc = session.active_process();
        if (proc && proc->state() == DevHostLifecycleState::Ready) {
            for (auto& [_, s] : streams_) {
                if (s.active) {
                    (void)try_sample_stream_locked(*proc, s, false, res.events);
                }
            }
        }
        res.result_json = "{\"emitted\":" + std::to_string(res.events.size()) + "}";
        return res;
    }
    if (ctx.method == "KovaDev.getScreencastMetrics") {
        const auto m = session_metrics(ctx.cdp_session_id);
        std::string out = "{";
        out += "\"active\":" + std::string(m.active ? "true" : "false");
        out += ",\"maxUnackedFrames\":" + std::to_string(m.max_unacked_frames);
        out += ",\"everyNthFrame\":" + std::to_string(m.every_nth_frame);
        out += ",\"unackedCount\":" + std::to_string(m.unacked_count);
        out += ",\"coalescedDirtyPending\":" + std::string(m.coalesced_dirty_pending ? "true" : "false");
        out += ",\"framesEmitted\":" + std::to_string(m.frames_emitted);
        out += ",\"framesAcked\":" + std::to_string(m.frames_acked);
        out += ",\"unchangedSkips\":" + std::to_string(m.unchanged_skips);
        out += ",\"backpressureCoalesced\":" + std::to_string(m.backpressure_coalesced);
        out += ",\"damageRect\":{\"x\":" + std::to_string(m.last_damage_x) +
               ",\"y\":" + std::to_string(m.last_damage_y) +
               ",\"width\":" + std::to_string(m.last_damage_width) +
               ",\"height\":" + std::to_string(m.last_damage_height) + "}";
        out += "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }
    return {.handled = false};
}

void install_cdp_screencast_handlers(CdpRouter& router, CdpScreencastManager& manager) {
    router.register_domain_handler(
        "Page", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_page_command(s, ctx);
        });
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
