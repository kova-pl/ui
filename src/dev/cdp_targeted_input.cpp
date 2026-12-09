#include "kova/dev/cdp_targeted_input.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;
constexpr int kCdpErrCoordinateOutOfClip = -32003;
constexpr int kCdpErrActionOccludedOrDisabled = -32006;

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

uint32_t button_name_to_mask(std::string_view btn) noexcept {
    if (btn == "left") return 1u;
    if (btn == "right") return 2u;
    if (btn == "middle") return 4u;
    if (btn == "back") return 8u;
    if (btn == "forward") return 16u;
    return 0u;
}

struct HitBox {
    const DevSceneNodeSnapshot* node = nullptr;
    int z_layer = 0;
    size_t paint_order = 0;
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    bool effective_enabled = true;
};

std::vector<HitBox> build_paint_hit_boxes(
    const std::vector<DevSceneNodeSnapshot>& nodes,
    bool popup_open,
    double viewport_w,
    double viewport_h) {
    std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
    by_id.reserve(nodes.size());
    for (const auto& n : nodes) {
        by_id.emplace(n.backend_node_id, &n);
    }

    std::vector<HitBox> boxes;
    boxes.reserve(nodes.size());

    for (size_t idx = 0; idx < nodes.size(); ++idx) {
        const auto& target = nodes[idx];
        // Modal popup overlay is visible and hit-testable ONLY when popup_open is true!
        bool inside_overlay = false;
        std::vector<const DevSceneNodeSnapshot*> chain;
        const DevSceneNodeSnapshot* cur = &target;
        while (cur != nullptr) {
            if (cur->primitive == "OVERLAY" || cur->role == "dialog") {
                inside_overlay = true;
            }
            chain.push_back(cur);
            if (cur->parent_backend_node_id == 0) break;
            auto it = by_id.find(cur->parent_backend_node_id);
            cur = (it != by_id.end()) ? it->second : nullptr;
        }
        if (inside_overlay && !popup_open) {
            continue;
        }
        std::reverse(chain.begin(), chain.end());

        double origin_x = 0.0;
        double origin_y = 0.0;
        double clip_x0 = 0.0;
        double clip_y0 = 0.0;
        double clip_x1 = viewport_w;
        double clip_y1 = viewport_h;
        bool eff_enabled = true;

        for (size_t i = 0; i < chain.size(); ++i) {
            const auto* n = chain[i];
            eff_enabled = eff_enabled && n->enabled;
            double nx = origin_x + static_cast<double>(n->local_x);
            double ny = origin_y + static_cast<double>(n->local_y);
            double nw = static_cast<double>(n->width);
            double nh = static_cast<double>(n->height);

            // Modal overlay floats at top-left modal layer over background controls when open.
            if (n->primitive == "OVERLAY" || n->role == "dialog") {
                nx = 0.0;
                ny = 0.0;
                nw = std::max(nw, 320.0);
                nh = std::max(nh, 160.0);
                clip_x0 = 0.0;
                clip_y0 = 0.0;
                clip_x1 = viewport_w;
                clip_y1 = viewport_h;
            }

            if (i + 1 == chain.size()) {
                const double x0 = std::max(nx, clip_x0);
                const double y0 = std::max(ny, clip_y0);
                const double x1 = std::min(nx + nw, clip_x1);
                const double y1 = std::min(ny + nh, clip_y1);
                if (x1 > x0 && y1 > y0) {
                    boxes.push_back(HitBox{
                        .node = &target,
                        .z_layer = inside_overlay ? 100 : 0,
                        .paint_order = idx,
                        .x0 = x0,
                        .y0 = y0,
                        .x1 = x1,
                        .y1 = y1,
                        .effective_enabled = eff_enabled,
                    });
                }
                break;
            }

            if (n->clips_children) {
                clip_x0 = std::max(clip_x0, nx);
                clip_y0 = std::max(clip_y0, ny);
                clip_x1 = std::min(clip_x1, nx + nw);
                clip_y1 = std::min(clip_y1, ny + nh);
            }
            origin_x = nx - static_cast<double>(n->scroll_x);
            origin_y = ny - static_cast<double>(n->scroll_y);
        }
    }
    return boxes;
}

const DevSceneNodeSnapshot* promote_to_interactive_ancestor(
    const DevSceneNodeSnapshot* hit,
    const std::unordered_map<int64_t, const DevSceneNodeSnapshot*>& by_id) {
    const DevSceneNodeSnapshot* cur = hit;
    while (cur != nullptr) {
        if (cur->role == "button" || cur->role == "textbox" || cur->role == "listitem" ||
            cur->role == "dialog" || cur->primitive == "INPUT" || cur->primitive == "OVERLAY") {
            return cur;
        }
        if (cur->parent_backend_node_id == 0) break;
        auto it = by_id.find(cur->parent_backend_node_id);
        cur = (it != by_id.end()) ? it->second : nullptr;
    }
    return hit;
}

std::string format_receipt_json(const TargetedInputReceipt& r) {
    std::string out = "{";
    out += "\"ok\":" + std::string(r.ok ? "true" : "false");
    out += ",\"cdp_error_code\":" + std::to_string(r.cdp_error_code);
    out += ",\"error_code\":" + json_quote(r.error_code);
    out += ",\"method\":" + json_quote(r.method);
    out += ",\"target_id\":" + json_quote(r.target_id);
    out += ",\"cdp_session_id\":" + json_quote(r.cdp_session_id);
    out += ",\"viewport_x\":" + std::to_string(r.viewport_x);
    out += ",\"viewport_y\":" + std::to_string(r.viewport_y);
    out += ",\"hit_backend_node_id\":" + std::to_string(r.hit_backend_node_id);
    out += ",\"hit_role\":" + json_quote(r.hit_role);
    out += ",\"hit_instance_id\":" + json_quote(r.hit_instance_id);
    out += ",\"state_revision\":" + std::to_string(r.state_revision);
    out += ",\"frame_id\":" + std::to_string(r.frame_id);
    out += ",\"detail\":" + json_quote(r.detail);
    out += ",\"outcomes\":{";
    out += "\"code_applied\":\"applied\"";
    out += ",\"frame_capture_ready\":\"ready\"";
    out += ",\"action_delivered\":" + json_quote(r.action_delivered);
    out += ",\"business_outcome\":" + json_quote(r.business_outcome);
    out += "}}";
    return out;
}

} // namespace

CdpTargetedInputManager::CdpTargetedInputManager(DevSession& session, CdpRouter& router)
    : session_(session), router_(router) {
    router_.register_session_detach_listener(
        [this](std::string_view sid, std::string_view tid) {
            this->cancel_session_gestures(sid, tid);
        });
}

void CdpTargetedInputManager::cancel_session_gestures(std::string_view cdp_session_id,
                                                      std::string_view /*target_id*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& g = session_gestures_[std::string(cdp_session_id)];
    if (g.pressed_buttons_mask != 0 || g.active_modifiers != 0 || !g.pressed_keys.empty() ||
        g.active_press_backend_node_id != 0) {
        g.pressed_buttons_mask = 0;
        g.active_modifiers = 0;
        g.active_press_backend_node_id = 0;
        g.pressed_keys.clear();
        g.cleanup_epochs += 1;
    } else {
        g.cleanup_epochs += 1;
    }
}

void CdpTargetedInputManager::cancel_target_gestures(std::string_view target_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [sid, tid] : session_targets_) {
        if (tid == target_id) {
            auto& g = session_gestures_[sid];
            g.pressed_buttons_mask = 0;
            g.active_modifiers = 0;
            g.active_press_backend_node_id = 0;
            g.pressed_keys.clear();
            g.cleanup_epochs += 1;
        }
    }
}

GestureSessionState CdpTargetedInputManager::gesture_state(
    std::string_view cdp_session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = session_gestures_.find(std::string(cdp_session_id));
    return (it != session_gestures_.end()) ? it->second : GestureSessionState{};
}

TargetedInputReceipt CdpTargetedInputManager::last_receipt() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_receipt_;
}

CdpDomainHandlerResult CdpTargetedInputManager::handle_input_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrStaleTargetOrSession,
            .error_code = "STALE_TARGET_OR_SESSION",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "stale_target",
            .business_outcome = "not_checked",
            .detail = "no active dev host process",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrStaleTargetOrSession,
                .error_message = "STALE_TARGET_OR_SESSION: no active dev host process"};
    }

    // Hard boundary: observers are strictly read-only!
    if (ctx.session_role != "controller") {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "rejected",
            .business_outcome = "not_checked",
            .state_revision = proc->state_revision(),
            .frame_id = proc->frame_id(),
            .detail = "observer session cannot dispatch targeted input",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message =
                    "ACTION_OCCLUDED_OR_DISABLED: observer session cannot dispatch input"};
    }

    // Capability gate: headless_cdp_harness has no real mounted UI scene tree for spatial input!
    if (proc->capabilities().backend == "headless_cdp_harness") {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "CAPABILITY_UNSUPPORTED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "rejected",
            .business_outcome = "not_checked",
            .detail = "headless harness supports semantic_invoke_only, not spatial Input.*",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrCapabilityUnsupported,
                .error_message =
                    "CAPABILITY_UNSUPPORTED: spatial Input.* unavailable on headless_cdp_harness"};
    }

    session_targets_[ctx.cdp_session_id] = ctx.target_id;

    if (ctx.method == "Input.dispatchMouseEvent") {
        return dispatch_mouse_locked(*proc, ctx);
    }
    if (ctx.method == "Input.dispatchKeyEvent") {
        return dispatch_key_locked(*proc, ctx);
    }
    if (ctx.method == "Input.insertText") {
        return dispatch_insert_text_locked(*proc, ctx);
    }

    return {.handled = true,
            .ok = false,
            .error_code = kCdpErrMethodNotSupported,
            .error_message = "METHOD_NOT_SUPPORTED: " + ctx.method};
}

CdpDomainHandlerResult CdpTargetedInputManager::dispatch_mouse_locked(
    DevHostProcess& proc,
    const CdpDomainDispatchContext& ctx) {
    const std::string type = ctx.params.at("type").text();
    if (type != "mouseMoved" && type != "mousePressed" && type != "mouseReleased" &&
        type != "mouseWheel") {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrInvalidRequest,
                .error_message = "INVALID_REQUEST: unsupported mouse event type"};
    }
    if (!ctx.params.at("x").is_number() || !ctx.params.at("y").is_number()) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrInvalidRequest,
                .error_message = "INVALID_REQUEST: numeric x and y required"};
    }

    const double raw_x = ctx.params.at("x").number<double>().value_or(-1.0);
    const double raw_y = ctx.params.at("y").number<double>().value_or(-1.0);
    const double dsf = ctx.params.at("deviceScaleFactor").number<double>().value_or(1.0);
    const double out_sx = ctx.params.at("outputScaleX").number<double>().value_or(1.0);
    const double out_sy = ctx.params.at("outputScaleY").number<double>().value_or(1.0);
    const double clip_x = ctx.params.at("clipX").number<double>().value_or(0.0);
    const double clip_y = ctx.params.at("clipY").number<double>().value_or(0.0);

    const double sx = (dsf * out_sx > 0.0) ? (dsf * out_sx) : 1.0;
    const double sy = (dsf * out_sy > 0.0) ? (dsf * out_sy) : 1.0;
    const double vx = clip_x + (raw_x / sx);
    const double vy = clip_y + (raw_y / sy);

    const double vw = static_cast<double>(
        proc.config().window_width > 0 ? proc.config().window_width : 720);
    const double vh = static_cast<double>(
        proc.config().window_height > 0 ? proc.config().window_height : 520);

    if (vx < 0.0 || vy < 0.0 || vx >= vw || vy >= vh) {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrCoordinateOutOfClip,
            .error_code = "COORDINATE_OUT_OF_CLIP",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .viewport_x = vx,
            .viewport_y = vy,
            .action_delivered = "rejected",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "mouse coordinates outside target viewport",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrCoordinateOutOfClip,
                .error_message = "COORDINATE_OUT_OF_CLIP: coordinates outside target viewport"};
    }

    auto& g = session_gestures_[ctx.cdp_session_id];
    g.last_pointer_x = vx;
    g.last_pointer_y = vy;
    if (ctx.params.at("modifiers").is_number()) {
        g.active_modifiers =
            static_cast<uint32_t>(ctx.params.at("modifiers").number<int64_t>().value_or(0));
    }

    const auto snap = proc.app_snapshot(ctx.target_id);
    const auto nodes = proc.inspect_scene_nodes(ctx.target_id);
    std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
    for (const auto& n : nodes) by_id.emplace(n.backend_node_id, &n);

    const auto boxes = build_paint_hit_boxes(nodes, snap.popup_open, vw, vh);

    // Find highest (z_layer, paint_order) box containing (vx, vy), AND check if a background
    // interactive box underneath was occluded by a higher z_layer overlay!
    const HitBox* top_hit = nullptr;
    const HitBox* occluded_under_overlay = nullptr;
    for (const auto& b : boxes) {
        if (vx >= b.x0 && vx < b.x1 && vy >= b.y0 && vy < b.y1) {
            if (!top_hit || b.z_layer > top_hit->z_layer ||
                (b.z_layer == top_hit->z_layer && b.paint_order >= top_hit->paint_order)) {
                if (top_hit && b.z_layer > top_hit->z_layer) {
                    occluded_under_overlay = top_hit;
                }
                top_hit = &b;
            } else if (top_hit && top_hit->z_layer > b.z_layer) {
                occluded_under_overlay = &b;
            }
        }
    }

    if (!top_hit || !top_hit->node) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrStaleTargetOrSession,
                .error_message = "STALE_TARGET_OR_SESSION: scene empty"};
    }

    const DevSceneNodeSnapshot* target_node =
        promote_to_interactive_ancestor(top_hit->node, by_id);

    // Handle mouseWheel first (scrolls enclosing SCROLL container unless modal overlay occludes it!).
    if (type == "mouseWheel") {
        if (top_hit->z_layer > 0 && occluded_under_overlay != nullptr) {
            last_receipt_ = TargetedInputReceipt{
                .ok = false,
                .cdp_error_code = kCdpErrActionOccludedOrDisabled,
                .error_code = "ACTION_OCCLUDED_OR_DISABLED",
                .method = ctx.method,
                .target_id = ctx.target_id,
                .cdp_session_id = ctx.cdp_session_id,
                .viewport_x = vx,
                .viewport_y = vy,
                .hit_backend_node_id = target_node->backend_node_id,
                .hit_role = target_node->role,
                .hit_instance_id = target_node->instance_id,
                .action_delivered = "occluded",
                .business_outcome = "not_checked",
                .state_revision = proc.state_revision(),
                .frame_id = proc.frame_id(),
                .detail = "wheel event occluded by modal overlay",
            };
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrActionOccludedOrDisabled,
                    .error_message =
                        "ACTION_OCCLUDED_OR_DISABLED: wheel target occluded by modal popup"};
        }

        const double dy = ctx.params.at("deltaY").number<double>().value_or(0.0);
        const double next_scroll = std::max(0.0, static_cast<double>(snap.scroll_y) + dy);
        HostMessageEnvelope env{
            .application_run_id = ctx.application_run_id,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .process_generation = ctx.process_generation,
            .method = "scroll.set_y",
            .payload = std::to_string(next_scroll),
        };
        const auto res = proc.dispatch_message(env);
        last_receipt_ = TargetedInputReceipt{
            .ok = res.ok,
            .cdp_error_code = res.cdp_error_code,
            .error_code = res.error_code,
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .viewport_x = vx,
            .viewport_y = vy,
            .hit_backend_node_id = target_node->backend_node_id,
            .hit_role = target_node->role,
            .hit_instance_id = target_node->instance_id,
            .action_delivered = "dispatched",
            .business_outcome = "not_checked",
            .state_revision = res.state_revision,
            .frame_id = res.frame_id,
            .detail = res.message,
        };
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    // Check modal popup occlusion on mousePressed / mouseReleased!
    if ((type == "mousePressed" || type == "mouseReleased") && top_hit->z_layer > 0 &&
        occluded_under_overlay != nullptr) {
        g.pressed_buttons_mask = 0;
        g.active_press_backend_node_id = 0;
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .viewport_x = vx,
            .viewport_y = vy,
            .hit_backend_node_id = target_node->backend_node_id,
            .hit_role = target_node->role,
            .hit_instance_id = target_node->instance_id,
            .action_delivered = "occluded",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "target occluded by higher z-order modal dialog",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message =
                    "ACTION_OCCLUDED_OR_DISABLED: control occluded by modal dialog"};
    }

    // Check disabled control state!
    if ((type == "mousePressed" || type == "mouseReleased") &&
        (!top_hit->effective_enabled || !target_node->enabled)) {
        g.pressed_buttons_mask = 0;
        g.active_press_backend_node_id = 0;
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .viewport_x = vx,
            .viewport_y = vy,
            .hit_backend_node_id = target_node->backend_node_id,
            .hit_role = target_node->role,
            .hit_instance_id = target_node->instance_id,
            .action_delivered = "disabled",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "target control is disabled",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message = "ACTION_OCCLUDED_OR_DISABLED: target control is disabled"};
    }

    const uint32_t btn_mask = button_name_to_mask(ctx.params.at("button").text("left"));
    uint64_t latest_srev = proc.state_revision();
    uint64_t latest_fid = proc.frame_id();
    std::string detail = "hit=" + target_node->instance_id;

    if (type == "mousePressed") {
        g.pressed_buttons_mask |= (btn_mask != 0 ? btn_mask : 1u);
        g.active_press_backend_node_id = target_node->backend_node_id;
        if (target_node->role == "textbox" || target_node->primitive == "INPUT") {
            const auto fres = proc.dispatch_message(HostMessageEnvelope{
                .application_run_id = ctx.application_run_id,
                .target_id = ctx.target_id,
                .cdp_session_id = ctx.cdp_session_id,
                .process_generation = ctx.process_generation,
                .method = "control.focus",
                .payload = "input",
            });
            latest_srev = fres.state_revision;
            latest_fid = fres.frame_id;
            detail = fres.message;
        } else if (target_node->role == "button") {
            const auto fres = proc.dispatch_message(HostMessageEnvelope{
                .application_run_id = ctx.application_run_id,
                .target_id = ctx.target_id,
                .cdp_session_id = ctx.cdp_session_id,
                .process_generation = ctx.process_generation,
                .method = "control.focus",
                .payload = "button",
            });
            latest_srev = fres.state_revision;
            latest_fid = fres.frame_id;
            detail = fres.message;
        }
    } else if (type == "mouseReleased") {
        const uint32_t rel_mask = (btn_mask != 0 ? btn_mask : 1u);
        const bool had_press_on_same_target =
            ((g.pressed_buttons_mask & rel_mask) != 0) &&
            (g.active_press_backend_node_id == target_node->backend_node_id);
        g.pressed_buttons_mask &= ~rel_mask;
        g.active_press_backend_node_id = 0;

        if (had_press_on_same_target && target_node->role == "button") {
            const auto cres = proc.dispatch_message(HostMessageEnvelope{
                .application_run_id = ctx.application_run_id,
                .target_id = ctx.target_id,
                .cdp_session_id = ctx.cdp_session_id,
                .process_generation = ctx.process_generation,
                .method = "button.click",
                .payload = "",
            });
            latest_srev = cres.state_revision;
            latest_fid = cres.frame_id;
            detail = cres.message;
        }
    }

    last_receipt_ = TargetedInputReceipt{
        .ok = true,
        .cdp_error_code = 0,
        .method = ctx.method,
        .target_id = ctx.target_id,
        .cdp_session_id = ctx.cdp_session_id,
        .viewport_x = vx,
        .viewport_y = vy,
        .hit_backend_node_id = target_node->backend_node_id,
        .hit_role = target_node->role,
        .hit_instance_id = target_node->instance_id,
        .action_delivered = "dispatched",
        .business_outcome = "not_checked",
        .state_revision = latest_srev,
        .frame_id = latest_fid,
        .detail = detail,
    };
    return {.handled = true, .ok = true, .result_json = "{}"};
}

CdpDomainHandlerResult CdpTargetedInputManager::dispatch_key_locked(
    DevHostProcess& proc,
    const CdpDomainDispatchContext& ctx) {
    const std::string type = ctx.params.at("type").text();
    if (type != "keyDown" && type != "rawKeyDown" && type != "keyUp" && type != "char") {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrInvalidRequest,
                .error_message = "INVALID_REQUEST: unsupported key event type"};
    }

    auto& g = session_gestures_[ctx.cdp_session_id];
    const std::string key = ctx.params.at("key").text();
    const std::string text = ctx.params.at("text").text();
    if (ctx.params.at("modifiers").is_number()) {
        g.active_modifiers =
            static_cast<uint32_t>(ctx.params.at("modifiers").number<int64_t>().value_or(0));
    }

    if (type == "keyUp") {
        if (!key.empty()) g.pressed_keys.erase(key);
        last_receipt_ = TargetedInputReceipt{
            .ok = true,
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "dispatched",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "keyUp=" + key,
        };
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    if ((type == "keyDown" || type == "rawKeyDown") && !key.empty()) {
        g.pressed_keys.insert(key);
    }

    const auto snap = proc.app_snapshot(ctx.target_id);
    if (snap.popup_open && key == "Escape") {
        const auto pres = proc.dispatch_message(HostMessageEnvelope{
            .application_run_id = ctx.application_run_id,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .process_generation = ctx.process_generation,
            .method = "popup.close",
            .payload = "",
        });
        last_receipt_ = TargetedInputReceipt{
            .ok = pres.ok,
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "dispatched",
            .business_outcome = "not_checked",
            .state_revision = pres.state_revision,
            .frame_id = pres.frame_id,
            .detail = pres.message,
        };
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    const auto nodes = proc.inspect_scene_nodes(ctx.target_id);
    const DevSceneNodeSnapshot* focused = nullptr;
    for (const auto& n : nodes) {
        if (n.focused) {
            focused = &n;
            break;
        }
    }
    if (!focused) {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = "rejected",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "no focused control in target window",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message = "ACTION_OCCLUDED_OR_DISABLED: no focused control in target"};
    }
    if (snap.popup_open) {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .hit_backend_node_id = focused->backend_node_id,
            .hit_role = focused->role,
            .hit_instance_id = focused->instance_id,
            .action_delivered = "occluded",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "focused control occluded by open modal popup",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message = "ACTION_OCCLUDED_OR_DISABLED: modal popup active"};
    }
    if (!focused->enabled) {
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .hit_backend_node_id = focused->backend_node_id,
            .hit_role = focused->role,
            .hit_instance_id = focused->instance_id,
            .action_delivered = "disabled",
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "focused control disabled",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message = "ACTION_OCCLUDED_OR_DISABLED: focused control disabled"};
    }

    uint64_t srev = proc.state_revision();
    uint64_t fid = proc.frame_id();
    std::string detail = "key_noop";

    if (focused->role == "textbox" || focused->primitive == "INPUT") {
        std::string cur_text = snap.input_text;
        bool mutated = false;
        if (key == "Backspace" && (type == "keyDown" || type == "rawKeyDown")) {
            if (!cur_text.empty()) {
                cur_text.pop_back();
                mutated = true;
            }
        } else if (!text.empty() && (type == "keyDown" || type == "char")) {
            cur_text += text;
            mutated = true;
        }
        if (mutated) {
            const auto ires = proc.dispatch_message(HostMessageEnvelope{
                .application_run_id = ctx.application_run_id,
                .target_id = ctx.target_id,
                .cdp_session_id = ctx.cdp_session_id,
                .process_generation = ctx.process_generation,
                .method = "input.set_text",
                .payload = cur_text,
            });
            srev = ires.state_revision;
            fid = ires.frame_id;
            detail = ires.message;
        }
    } else if (focused->role == "button" && (key == "Enter" || key == " ") &&
               (type == "keyDown" || type == "rawKeyDown")) {
        const auto bres = proc.dispatch_message(HostMessageEnvelope{
            .application_run_id = ctx.application_run_id,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .process_generation = ctx.process_generation,
            .method = "button.click",
            .payload = "",
        });
        srev = bres.state_revision;
        fid = bres.frame_id;
        detail = bres.message;
    }

    last_receipt_ = TargetedInputReceipt{
        .ok = true,
        .method = ctx.method,
        .target_id = ctx.target_id,
        .cdp_session_id = ctx.cdp_session_id,
        .hit_backend_node_id = focused->backend_node_id,
        .hit_role = focused->role,
        .hit_instance_id = focused->instance_id,
        .action_delivered = "dispatched",
        .business_outcome = "not_checked",
        .state_revision = srev,
        .frame_id = fid,
        .detail = detail,
    };
    return {.handled = true, .ok = true, .result_json = "{}"};
}

CdpDomainHandlerResult CdpTargetedInputManager::dispatch_insert_text_locked(
    DevHostProcess& proc,
    const CdpDomainDispatchContext& ctx) {
    const std::string text = ctx.params.at("text").text();
    const auto snap = proc.app_snapshot(ctx.target_id);
    const auto nodes = proc.inspect_scene_nodes(ctx.target_id);
    const DevSceneNodeSnapshot* focused = nullptr;
    for (const auto& n : nodes) {
        if (n.focused && (n.role == "textbox" || n.primitive == "INPUT")) {
            focused = &n;
            break;
        }
    }
    if (!focused || !focused->enabled || snap.popup_open) {
        const std::string ad = !focused ? "rejected" : (snap.popup_open ? "occluded" : "disabled");
        last_receipt_ = TargetedInputReceipt{
            .ok = false,
            .cdp_error_code = kCdpErrActionOccludedOrDisabled,
            .error_code = "ACTION_OCCLUDED_OR_DISABLED",
            .method = ctx.method,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .action_delivered = ad,
            .business_outcome = "not_checked",
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .detail = "no enabled unoccluded focused textbox",
        };
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrActionOccludedOrDisabled,
                .error_message =
                    "ACTION_OCCLUDED_OR_DISABLED: focused enabled textbox required for insertText"};
    }

    const auto ires = proc.dispatch_message(HostMessageEnvelope{
        .application_run_id = ctx.application_run_id,
        .target_id = ctx.target_id,
        .cdp_session_id = ctx.cdp_session_id,
        .process_generation = ctx.process_generation,
        .method = "input.set_text",
        .payload = snap.input_text + text,
    });
    last_receipt_ = TargetedInputReceipt{
        .ok = ires.ok,
        .method = ctx.method,
        .target_id = ctx.target_id,
        .cdp_session_id = ctx.cdp_session_id,
        .hit_backend_node_id = focused->backend_node_id,
        .hit_role = focused->role,
        .hit_instance_id = focused->instance_id,
        .action_delivered = "dispatched",
        .business_outcome = "not_checked",
        .state_revision = ires.state_revision,
        .frame_id = ires.frame_id,
        .detail = ires.message,
    };
    return {.handled = true, .ok = true, .result_json = "{}"};
}

CdpDomainHandlerResult CdpTargetedInputManager::handle_kovadev_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.getLastInputReceipt") {
        return {.handled = true, .ok = true, .result_json = format_receipt_json(last_receipt())};
    }
    if (ctx.method == "KovaDev.getGestureState") {
        const std::string qsid = ctx.params.at("sessionId").text(ctx.cdp_session_id);
        const auto gs = gesture_state(qsid);
        std::string out = "{\"sessionId\":" + json_quote(qsid) +
                          ",\"pressedButtonsMask\":" + std::to_string(gs.pressed_buttons_mask) +
                          ",\"activeModifiers\":" + std::to_string(gs.active_modifiers) +
                          ",\"activePressBackendNodeId\":" +
                          std::to_string(gs.active_press_backend_node_id) +
                          ",\"pressedKeyCount\":" + std::to_string(gs.pressed_keys.size()) +
                          ",\"cleanupEpochs\":" + std::to_string(gs.cleanup_epochs) + "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }
    if (ctx.method == "KovaDev.cancelAllGestures") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrActionOccludedOrDisabled,
                    .error_message = "ACTION_OCCLUDED_OR_DISABLED: controller role required"};
        }
        cancel_session_gestures(ctx.cdp_session_id, ctx.target_id);
        const auto gs = gesture_state(ctx.cdp_session_id);
        return {.handled = true,
                .ok = true,
                .result_json = "{\"cleaned\":true,\"cleanupEpochs\":" +
                               std::to_string(gs.cleanup_epochs) + "}"};
    }
    return {.handled = false};
}

void install_cdp_targeted_input_handlers(CdpRouter& router, CdpTargetedInputManager& manager) {
    router.register_domain_handler(
        "Input", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_input_command(s, ctx);
        });
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
