#include "kova/dev/cdp_client_compat.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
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

std::string format_num(double v) {
    if (std::fabs(v - std::round(v)) < 1e-6) {
        return std::to_string(static_cast<long long>(std::llround(v)));
    }
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.4f", v);
    return std::string(buf);
}

struct ClippedBox {
    bool in_clip = false;
    double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
};

ClippedBox compute_node_quad_box(
    const DevSceneNodeSnapshot& target,
    const std::unordered_map<int64_t, const DevSceneNodeSnapshot*>& by_id,
    double viewport_w,
    double viewport_h) {
    std::vector<const DevSceneNodeSnapshot*> chain;
    const DevSceneNodeSnapshot* cur = &target;
    while (cur != nullptr) {
        chain.push_back(cur);
        if (cur->parent_backend_node_id == 0) break;
        auto it = by_id.find(cur->parent_backend_node_id);
        cur = (it != by_id.end()) ? it->second : nullptr;
    }
    std::reverse(chain.begin(), chain.end());

    double origin_x = 0.0;
    double origin_y = 0.0;
    double clip_x0 = 0.0;
    double clip_y0 = 0.0;
    double clip_x1 = viewport_w;
    double clip_y1 = viewport_h;

    for (size_t i = 0; i < chain.size(); ++i) {
        const auto* n = chain[i];
        const double nx = origin_x + static_cast<double>(n->local_x);
        const double ny = origin_y + static_cast<double>(n->local_y);
        const double nw = static_cast<double>(n->width);
        const double nh = static_cast<double>(n->height);

        if (i + 1 == chain.size()) {
            const double x0 = std::max(nx, clip_x0);
            const double y0 = std::max(ny, clip_y0);
            const double x1 = std::min(nx + nw, clip_x1);
            const double y1 = std::min(ny + nh, clip_y1);
            if (x1 <= x0 || y1 <= y0) return ClippedBox{.in_clip = false};
            return ClippedBox{.in_clip = true, .x0 = x0, .y0 = y0, .x1 = x1, .y1 = y1};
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
    return ClippedBox{.in_clip = false};
}

} // namespace

CdpClientCompatFacade::CdpClientCompatFacade(DevSession& session, CdpRouter& router)
    : session_(session), router_(router) {
    router_.register_session_detach_listener(
        [this](std::string_view sid, std::string_view /*tid*/) {
            this->purge_session_state(sid);
        });
}

void CdpClientCompatFacade::purge_session_state(std::string_view cdp_session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    enabled_domains_.erase(std::string(cdp_session_id));
    for (auto it = remote_objects_.begin(); it != remote_objects_.end();) {
        if (it->second.cdp_session_id == cdp_session_id) {
            it = remote_objects_.erase(it);
        } else {
            ++it;
        }
    }
}

bool CdpClientCompatFacade::is_domain_enabled(std::string_view cdp_session_id,
                                              std::string_view domain) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = enabled_domains_.find(std::string(cdp_session_id));
    if (it == enabled_domains_.end()) return false;
    return it->second.contains(std::string(domain));
}

size_t CdpClientCompatFacade::live_remote_object_count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return remote_objects_.size();
}

CdpDomainHandlerResult CdpClientCompatFacade::handle_page_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "Page.enable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].insert("Page");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    if (ctx.method == "Page.disable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].erase("Page");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    if (ctx.method == "Page.getFrameTree") {
        const auto* proc = session.active_process();
        if (!proc || proc->state() != DevHostLifecycleState::Ready) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: no active process"};
        }
        std::string res = "{\"frameTree\":{\"frame\":{";
        res += "\"id\":" + json_quote(ctx.target_id);
        res += ",\"loaderId\":" + json_quote(proc->config().application_run_id);
        res += ",\"url\":" + json_quote("kova://window/" + ctx.target_id);
        res += ",\"domainAndRegistry\":\"kova.local\"";
        res += ",\"securityOrigin\":\"kova://window\"";
        res += ",\"mimeType\":\"application/x-kova-native-ui\"";
        res += "}}}";
        return {.handled = true, .ok = true, .result_json = std::move(res)};
    }
    if (ctx.method == "Page.navigate") {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrMethodNotSupported,
                .error_message =
                    "METHOD_NOT_SUPPORTED: Page.navigate is unsupported on native KovaUI host"};
    }
    return {.handled = false};
}

CdpDomainHandlerResult CdpClientCompatFacade::handle_dom_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "DOM.enable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].insert("DOM");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    if (ctx.method == "DOM.disable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].erase("DOM");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    auto* proc = session.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrStaleTargetOrSession,
                .error_message = "STALE_TARGET_OR_SESSION: no active process"};
    }

    if (ctx.method == "DOM.getContentQuads") {
        const int64_t qid =
            ctx.params.at("backendNodeId")
                .number<int64_t>()
                .value_or(ctx.params.at("nodeId").number<int64_t>().value_or(0));
        if (qid <= 0) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: integer backendNodeId or nodeId required"};
        }
        const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
        std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
        for (const auto& n : nodes) by_id.emplace(n.backend_node_id, &n);
        auto it = by_id.find(qid);
        if (it == by_id.end()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
        }
        const double vw = static_cast<double>(
            proc->config().window_width > 0 ? proc->config().window_width : 720);
        const double vh = static_cast<double>(
            proc->config().window_height > 0 ? proc->config().window_height : 520);
        const auto box = compute_node_quad_box(*it->second, by_id, vw, vh);
        if (!box.in_clip) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCoordinateOutOfClip,
                    .error_message = "COORDINATE_OUT_OF_CLIP: node scrolled outside clip"};
        }
        std::string res = "{\"quads\":[[";
        res += format_num(box.x0) + "," + format_num(box.y0) + ",";
        res += format_num(box.x1) + "," + format_num(box.y0) + ",";
        res += format_num(box.x1) + "," + format_num(box.y1) + ",";
        res += format_num(box.x0) + "," + format_num(box.y1);
        res += "]]}";
        return {.handled = true, .ok = true, .result_json = std::move(res)};
    }

    if (ctx.method == "DOM.focus") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrActionOccludedOrDisabled,
                    .error_message =
                        "ACTION_OCCLUDED_OR_DISABLED: observer session cannot call DOM.focus"};
        }
        const int64_t qid =
            ctx.params.at("backendNodeId")
                .number<int64_t>()
                .value_or(ctx.params.at("nodeId").number<int64_t>().value_or(0));
        if (qid <= 0) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: backendNodeId required for DOM.focus"};
        }
        const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
        const DevSceneNodeSnapshot* found = nullptr;
        for (const auto& n : nodes) {
            if (n.backend_node_id == qid) {
                found = &n;
                break;
            }
        }
        if (!found) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
        }
        if (!found->enabled || (found->role != "button" && found->role != "textbox" &&
                                found->primitive != "INPUT")) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrActionOccludedOrDisabled,
                    .error_message =
                        "ACTION_OCCLUDED_OR_DISABLED: node is disabled or non-focusable"};
        }
        const std::string payload =
            (found->role == "textbox" || found->primitive == "INPUT") ? "input" : "button";
        (void)proc->dispatch_message(HostMessageEnvelope{
            .application_run_id = ctx.application_run_id,
            .target_id = ctx.target_id,
            .cdp_session_id = ctx.cdp_session_id,
            .process_generation = ctx.process_generation,
            .method = "control.focus",
            .payload = payload,
        });
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    // Tracked generation-bound DOM.resolveNode -> Runtime.getProperties -> Runtime.releaseObject
    if (ctx.method == "DOM.resolveNode") {
        const int64_t qid =
            ctx.params.at("backendNodeId")
                .number<int64_t>()
                .value_or(ctx.params.at("nodeId").number<int64_t>().value_or(0));
        if (qid <= 0) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: integer backendNodeId required"};
        }
        const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
        const DevSceneNodeSnapshot* found = nullptr;
        for (const auto& n : nodes) {
            if (n.backend_node_id == qid) {
                found = &n;
                break;
            }
        }
        if (!found) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const uint64_t oseq = next_object_seq_++;
        const std::string oid = "kova_obj_g" + std::to_string(ctx.process_generation) + "_" +
                                std::to_string(qid) + "_" + std::to_string(oseq);
        remote_objects_[oid] = RemoteNodeObject{
            .object_id = oid,
            .cdp_session_id = ctx.cdp_session_id,
            .target_id = ctx.target_id,
            .process_generation = ctx.process_generation,
            .backend_node_id = qid,
        };
        std::string res = "{\"object\":{\"type\":\"object\",\"subtype\":\"node\"";
        res += ",\"className\":" + json_quote("Kova" + found->primitive);
        res += ",\"description\":" + json_quote(found->primitive + "#" + found->instance_id);
        res += ",\"objectId\":" + json_quote(oid);
        res += "}}";
        return {.handled = true, .ok = true, .result_json = std::move(res)};
    }

    return {.handled = false};
}

CdpDomainHandlerResult CdpClientCompatFacade::handle_ax_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "Accessibility.enable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].insert("Accessibility");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    if (ctx.method == "Accessibility.disable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].erase("Accessibility");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    return {.handled = false};
}

CdpDomainHandlerResult CdpClientCompatFacade::handle_runtime_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "Runtime.enable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].insert("Runtime");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }
    if (ctx.method == "Runtime.disable") {
        std::lock_guard<std::mutex> lock(mutex_);
        enabled_domains_[ctx.cdp_session_id].erase("Runtime");
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    if (ctx.method == "Runtime.releaseObject") {
        const std::string oid = ctx.params.at("objectId").text();
        if (oid.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: string objectId required"};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = remote_objects_.find(oid);
        if (it == remote_objects_.end() || it->second.cdp_session_id != ctx.cdp_session_id) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message =
                        "STALE_TARGET_OR_SESSION: objectId already released or unknown"};
        }
        remote_objects_.erase(it);
        return {.handled = true, .ok = true, .result_json = "{}"};
    }

    if (ctx.method == "Runtime.getProperties") {
        const std::string oid = ctx.params.at("objectId").text();
        if (oid.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: string objectId required"};
        }
        RemoteNodeObject robj;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = remote_objects_.find(oid);
            if (it == remote_objects_.end() || it->second.cdp_session_id != ctx.cdp_session_id ||
                it->second.process_generation != ctx.process_generation) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message =
                            "STALE_TARGET_OR_SESSION: stale or released RemoteObject handle"};
            }
            robj = it->second;
        }

        const auto* proc = session.active_process();
        if (!proc || proc->state() != DevHostLifecycleState::Ready) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: no active process"};
        }
        const auto nodes = proc->inspect_scene_nodes(robj.target_id);
        const DevSceneNodeSnapshot* found = nullptr;
        for (const auto& n : nodes) {
            if (n.backend_node_id == robj.backend_node_id) {
                found = &n;
                break;
            }
        }
        if (!found) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message =
                        "STALE_TARGET_OR_SESSION: underlying UI node unmounted or reloaded"};
        }

        auto add_str_prop = [](std::string& arr, bool& first, std::string_view k,
                               std::string_view v) {
            if (!first) arr += ",";
            first = false;
            arr += "{\"name\":" + json_quote(k) +
                   ",\"value\":{\"type\":\"string\",\"value\":" + json_quote(v) +
                   "},\"writable\":false,\"configurable\":false,\"enumerable\":true,\"isOwn\":true}";
        };
        auto add_bool_prop = [](std::string& arr, bool& first, std::string_view k, bool v) {
            if (!first) arr += ",";
            first = false;
            arr += "{\"name\":" + json_quote(k) +
                   ",\"value\":{\"type\":\"boolean\",\"value\":" +
                   std::string(v ? "true" : "false") +
                   "},\"writable\":false,\"configurable\":false,\"enumerable\":true,\"isOwn\":true}";
        };

        std::string props = "{\"result\":[";
        bool first = true;
        add_str_prop(props, first, "role", found->role);
        add_str_prop(props, first, "name", found->name);
        add_str_prop(props, first, "value", found->value);
        add_str_prop(props, first, "templateId", found->template_id);
        add_str_prop(props, first, "instanceId", found->instance_id);
        add_bool_prop(props, first, "enabled", found->enabled);
        add_bool_prop(props, first, "focused", found->focused);
        props += "]}";
        return {.handled = true, .ok = true, .result_json = std::move(props)};
    }

    // Explicitly reject Runtime.evaluate / Runtime.callFunctionOn (-32601) — never spoof JS execution!
    return {.handled = true,
            .ok = false,
            .error_code = kCdpErrMethodNotSupported,
            .error_message = "METHOD_NOT_SUPPORTED: " + ctx.method +
                             " is forbidden on native KovaUI host (no arbitrary JS evaluation)"};
}

void install_cdp_client_compat_handlers(CdpRouter& router, CdpClientCompatFacade& facade) {
    router.register_domain_handler(
        "Page", [&facade](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return facade.handle_page_command(s, ctx);
        });
    router.register_domain_handler(
        "DOM", [&facade](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return facade.handle_dom_command(s, ctx);
        });
    router.register_domain_handler(
        "Accessibility", [&facade](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return facade.handle_ax_command(s, ctx);
        });
    router.register_domain_handler(
        "Runtime", [&facade](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return facade.handle_runtime_command(s, ctx);
        });
}

} // namespace kova::dev
