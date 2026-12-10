#include "kova/dev/cdp_dom_ax.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;
constexpr int kCdpErrCoordinateOutOfClip = -32003;

struct DirtyComponentDiagnosticEntry {
    int64_t backend_node_id = 0;
    std::string instance_id;
    std::string paint_invalidation_reason;
    uint64_t cpu_layout_us = 0;
    uint64_t cpu_raster_us = 0;
    uint64_t gpu_pass_us = 0;
    uint64_t atlas_bytes = 0;
    uint64_t buffer_bytes = 0;
};

struct DomAxDiagnosticsBridgeState {
    std::mutex mutex;
    bool diagnostics_enabled = false;
    std::unordered_set<std::string> protected_instance_ids;
    std::unordered_set<int64_t> protected_backend_node_ids;
    std::vector<DirtyComponentDiagnosticEntry> dirty_entries;
};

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

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool contains_sensitive_keyword(std::string_view s) {
    const std::string lower = to_lower_ascii(s);
    return lower.find("password") != std::string::npos ||
           lower.find("secret") != std::string::npos ||
           lower.find("api_token") != std::string::npos ||
           lower.find("auth_token") != std::string::npos ||
           lower.find("terminal_echo_hidden") != std::string::npos;
}

bool should_redact_node(const DevSceneNodeSnapshot& node,
                        const std::unordered_set<std::string>& protected_instances,
                        const std::unordered_set<int64_t>& protected_nodes) {
    if (protected_nodes.contains(node.backend_node_id)) return true;
    if (!node.instance_id.empty() && protected_instances.contains(node.instance_id)) return true;
    if (to_lower_ascii(node.role) == "password" ||
        to_lower_ascii(node.primitive) == "password_input") {
        return true;
    }
    return contains_sensitive_keyword(node.name) ||
           contains_sensitive_keyword(node.instance_id) ||
           contains_sensitive_keyword(node.template_id);
}

struct ProjectedRect {
    bool in_clip = true;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
};

ProjectedRect compute_viewport_clipped_box(
    const DevSceneNodeSnapshot& target,
    const std::unordered_map<int64_t, const DevSceneNodeSnapshot*>& by_id,
    double viewport_w,
    double viewport_h,
    double scale) {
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
            const double x0 = std::max(nx, clip_x0) * scale;
            const double y0 = std::max(ny, clip_y0) * scale;
            const double x1 = std::min(nx + nw, clip_x1) * scale;
            const double y1 = std::min(ny + nh, clip_y1) * scale;
            if (x1 <= x0 || y1 <= y0) {
                return ProjectedRect{.in_clip = false};
            }
            return ProjectedRect{
                .in_clip = true,
                .x = x0,
                .y = y0,
                .w = x1 - x0,
                .h = y1 - y0,
            };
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
    return ProjectedRect{.in_clip = false};
}

void write_dom_node_json(
    std::string& out,
    const DevSceneNodeSnapshot& node,
    const std::unordered_map<int64_t, const DevSceneNodeSnapshot*>& by_id,
    int depth_remaining,
    const std::unordered_set<std::string>& protected_instances,
    const std::unordered_set<int64_t>& protected_nodes) {
    const std::string lower_tag = to_lower_ascii(node.primitive);
    const bool redacted = should_redact_node(node, protected_instances, protected_nodes);
    const std::string_view safe_val = redacted ? std::string_view("[REDACTED]")
                                               : std::string_view(node.value);
    out += "{";
    out += "\"nodeId\":" + std::to_string(node.backend_node_id);
    out += ",\"backendNodeId\":" + std::to_string(node.backend_node_id);
    out += ",\"nodeType\":1";
    out += ",\"nodeName\":" + json_quote(node.primitive);
    out += ",\"localName\":" + json_quote(lower_tag);
    out += ",\"nodeValue\":" + json_quote(safe_val);
    out += ",\"childNodeCount\":" + std::to_string(node.child_backend_node_ids.size());
    out += ",\"attributes\":[";
    out += "\"data-kova-role\"," + json_quote(node.role);
    out += ",\"data-kova-name\"," + json_quote(node.name);
    out += ",\"data-kova-template-id\"," + json_quote(node.template_id);
    out += ",\"data-kova-instance-id\"," + json_quote(node.instance_id);
    out += ",\"data-kova-native-peer\"," + json_quote(node.native_peer_id);
    out += ",\"data-kova-enabled\"," + json_quote(node.enabled ? "true" : "false");
    out += ",\"data-kova-focused\"," + json_quote(node.focused ? "true" : "false");
    if (redacted) {
        out += ",\"data-kova-redacted\",\"true\"";
    }
    out += "]";
    if (depth_remaining != 0) {
        out += ",\"children\":[";
        bool first = true;
        for (int64_t child_id : node.child_backend_node_ids) {
            auto it = by_id.find(child_id);
            if (it == by_id.end()) continue;
            if (!first) out += ",";
            first = false;
            write_dom_node_json(out, *it->second, by_id,
                                depth_remaining > 0 ? depth_remaining - 1 : -1,
                                protected_instances, protected_nodes);
        }
        out += "]";
    }
    out += "}";
}

void write_ax_node_json(std::string& out,
                        const DevSceneNodeSnapshot& n,
                        const std::unordered_set<std::string>& protected_instances,
                        const std::unordered_set<int64_t>& protected_nodes) {
    const bool redacted = should_redact_node(n, protected_instances, protected_nodes);
    const std::string_view safe_val = redacted ? std::string_view("[REDACTED]")
                                               : std::string_view(n.value);
    out += "{";
    out += "\"nodeId\":" + json_quote("ax_" + std::to_string(n.backend_node_id));
    out += ",\"ignored\":false";
    out += ",\"role\":{\"type\":\"role\",\"value\":" + json_quote(n.role) + "}";
    out += ",\"name\":{\"type\":\"computedString\",\"value\":" + json_quote(n.name) + "}";
    out += ",\"value\":{\"type\":\"string\",\"value\":" + json_quote(safe_val) + "}";
    out += ",\"properties\":[";
    out += "{\"name\":\"disabled\",\"value\":{\"type\":\"booleanOrUndefined\",\"value\":";
    out += (!n.enabled ? "true" : "false");
    out += "}},{\"name\":\"focused\",\"value\":{\"type\":\"booleanOrUndefined\",\"value\":";
    out += (n.focused ? "true" : "false");
    if (redacted) {
        out += "}},{\"name\":\"redacted\",\"value\":{\"type\":\"booleanOrUndefined\",\"value\":true";
    }
    out += "}}]";
    out += ",\"backendDOMNodeId\":" + std::to_string(n.backend_node_id);
    out += ",\"childIds\":[";
    for (size_t i = 0; i < n.child_backend_node_ids.size(); ++i) {
        if (i > 0) out += ",";
        out += json_quote("ax_" + std::to_string(n.child_backend_node_ids[i]));
    }
    out += "]}";
}

} // namespace

void install_cdp_dom_ax_handlers(CdpRouter& router) {
    auto bridge_state = std::make_shared<DomAxDiagnosticsBridgeState>();

    // --- DOM domain (DOM.getDocument, DOM.getBoxModel; CSS/mutation explicitly unsupported) ---
    router.register_domain_handler(
        "DOM",
        [bridge_state](DevSession& session, const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            auto* proc = session.active_process();
            if (!proc) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: no active process"};
            }
            const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
            if (nodes.empty()) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: target scene unavailable"};
            }
            std::unordered_map<int64_t, const DevSceneNodeSnapshot*> by_id;
            const DevSceneNodeSnapshot* root_node = nullptr;
            for (const auto& n : nodes) {
                by_id[n.backend_node_id] = &n;
                if (n.parent_backend_node_id == 0 && !root_node) {
                    root_node = &n;
                }
            }

            if (ctx.method == "DOM.getDocument") {
                int depth = -1;
                if (ctx.params.is_object() && ctx.params.at("depth").is_number()) {
                    depth = ctx.params.at("depth").number<int>().value_or(-1);
                }
                std::unordered_set<std::string> prot_inst;
                std::unordered_set<int64_t> prot_nodes;
                {
                    std::lock_guard<std::mutex> lock(bridge_state->mutex);
                    prot_inst = bridge_state->protected_instance_ids;
                    prot_nodes = bridge_state->protected_backend_node_ids;
                }
                std::string doc_json = "{\"root\":{\"nodeId\":1,\"backendNodeId\":1,"
                                       "\"nodeType\":9,\"nodeName\":\"#document\","
                                       "\"localName\":\"\",\"nodeValue\":\"\","
                                       "\"childNodeCount\":1,\"children\":[";
                if (root_node) {
                    write_dom_node_json(doc_json, *root_node, by_id, depth, prot_inst, prot_nodes);
                }
                doc_json += "]}}";
                return {.handled = true, .ok = true, .result_json = std::move(doc_json)};
            }

            if (ctx.method == "DOM.getBoxModel") {
                int64_t query_id = 0;
                if (ctx.params.is_object()) {
                    if (ctx.params.at("backendNodeId").is_number()) {
                        query_id = ctx.params.at("backendNodeId").number<int64_t>().value_or(0);
                    } else if (ctx.params.at("nodeId").is_number()) {
                        query_id = ctx.params.at("nodeId").number<int64_t>().value_or(0);
                    }
                }
                if (query_id <= 0) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrInvalidRequest,
                            .error_message = "INVALID_REQUEST: integer backendNodeId required"};
                }
                auto it = by_id.find(query_id);
                if (it == by_id.end()) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrStaleTargetOrSession,
                            .error_message =
                                "STALE_TARGET_OR_SESSION: backendNodeId deleted, reordered-out, or stale"};
                }

                double scale = 1.0;
                if (ctx.params.is_object() && ctx.params.at("deviceScaleFactor").is_number()) {
                    scale = ctx.params.at("deviceScaleFactor").number<double>().value_or(1.0);
                    if (scale <= 0.0) scale = 1.0;
                }
                const double vw = static_cast<double>(
                    proc->config().window_width > 0 ? proc->config().window_width : 720);
                const double vh = static_cast<double>(
                    proc->config().window_height > 0 ? proc->config().window_height : 520);
                const auto box = compute_viewport_clipped_box(*it->second, by_id, vw, vh, scale);
                if (!box.in_clip) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCoordinateOutOfClip,
                            .error_message =
                                "COORDINATE_OUT_OF_CLIP: node scrolled or clipped outside viewport"};
                }

                const std::string x0 = format_num(box.x);
                const std::string y0 = format_num(box.y);
                const std::string x1 = format_num(box.x + box.w);
                const std::string y1 = format_num(box.y + box.h);
                const std::string quad =
                    "[" + x0 + "," + y0 + "," + x1 + "," + y0 + "," +
                    x1 + "," + y1 + "," + x0 + "," + y1 + "]";
                std::string res = "{\"model\":{\"content\":" + quad +
                                  ",\"padding\":" + quad +
                                  ",\"border\":" + quad +
                                  ",\"margin\":" + quad +
                                  ",\"width\":" + format_num(box.w) +
                                  ",\"height\":" + format_num(box.h) + "}}";
                return {.handled = true, .ok = true, .result_json = std::move(res)};
            }

            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrMethodNotSupported,
                    .error_message = "METHOD_NOT_SUPPORTED: " + ctx.method};
        });

    // --- Accessibility domain (Accessibility.getFullAXTree, Accessibility.getPartialAXTree) ---
    router.register_domain_handler(
        "Accessibility",
        [bridge_state](DevSession& session, const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            auto* proc = session.active_process();
            if (!proc) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: no active process"};
            }
            const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
            if (nodes.empty()) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: target scene unavailable"};
            }
            std::unordered_set<std::string> prot_inst;
            std::unordered_set<int64_t> prot_nodes;
            {
                std::lock_guard<std::mutex> lock(bridge_state->mutex);
                prot_inst = bridge_state->protected_instance_ids;
                prot_nodes = bridge_state->protected_backend_node_ids;
            }

            if (ctx.method == "Accessibility.getFullAXTree") {
                std::string res = "{\"nodes\":[";
                for (size_t i = 0; i < nodes.size(); ++i) {
                    if (i > 0) res += ",";
                    write_ax_node_json(res, nodes[i], prot_inst, prot_nodes);
                }
                res += "]}";
                return {.handled = true, .ok = true, .result_json = std::move(res)};
            }

            if (ctx.method == "Accessibility.getPartialAXTree") {
                const int64_t query_id =
                    ctx.params.at("backendNodeId").number<int64_t>().value_or(0);
                if (query_id <= 0) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrInvalidRequest,
                            .error_message = "INVALID_REQUEST: integer backendNodeId required"};
                }
                auto it = std::find_if(nodes.begin(), nodes.end(),
                                       [&](const DevSceneNodeSnapshot& n) {
                                           return n.backend_node_id == query_id;
                                       });
                if (it == nodes.end()) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrStaleTargetOrSession,
                            .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
                }
                std::string res = "{\"nodes\":[";
                write_ax_node_json(res, *it, prot_inst, prot_nodes);
                res += "]}";
                return {.handled = true, .ok = true, .result_json = std::move(res)};
            }

            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrMethodNotSupported,
                    .error_message = "METHOD_NOT_SUPPORTED: " + ctx.method};
        });

    // --- KovaDev.{getNodeProvenance,configureRenderDiagnostics,recordDirtyRenderSample,
    //              getRenderDiagnostics,queryVirtualRows} (KOV-608, KOV-986) ---
    router.register_domain_handler(
        "KovaDev",
        [bridge_state](DevSession& session, const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            if (ctx.method == "KovaDev.configureRenderDiagnostics") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = "OBSERVER_READ_ONLY: controller required"};
                }
                std::lock_guard<std::mutex> lock(bridge_state->mutex);
                if (ctx.params.at("enabled").is_bool()) {
                    bridge_state->diagnostics_enabled = ctx.params.at("enabled").flag();
                    if (!bridge_state->diagnostics_enabled) {
                        bridge_state->dirty_entries.clear();
                    }
                }
                if (ctx.params.at("clearEntries").flag()) {
                    bridge_state->dirty_entries.clear();
                }
                if (ctx.params.at("protectedInstanceIds").is_array()) {
                    bridge_state->protected_instance_ids.clear();
                    for (const auto item : ctx.params.at("protectedInstanceIds").items()) {
                        if (!item.text().empty()) {
                            bridge_state->protected_instance_ids.insert(item.text());
                        }
                    }
                }
                if (ctx.params.at("protectedBackendNodeIds").is_array()) {
                    bridge_state->protected_backend_node_ids.clear();
                    for (const auto item : ctx.params.at("protectedBackendNodeIds").items()) {
                        if (auto nid = item.number<int64_t>()) {
                            bridge_state->protected_backend_node_ids.insert(*nid);
                        }
                    }
                }
                return {.handled = true,
                        .ok = true,
                        .result_json = std::string("{\"ok\":true,\"enabled\":") +
                                       (bridge_state->diagnostics_enabled ? "true}" : "false}")};
            }

            if (ctx.method == "KovaDev.recordDirtyRenderSample") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = "OBSERVER_READ_ONLY: controller required"};
                }
                std::lock_guard<std::mutex> lock(bridge_state->mutex);
                // Zero collection overhead when diagnostics are disabled!
                if (!bridge_state->diagnostics_enabled) {
                    return {.handled = true,
                            .ok = true,
                            .result_json = "{\"ok\":true,\"recorded\":false}"};
                }
                DirtyComponentDiagnosticEntry e;
                e.backend_node_id = ctx.params.at("backendNodeId").number<int64_t>().value_or(0);
                e.instance_id = ctx.params.at("instanceId").text();
                e.paint_invalidation_reason =
                    ctx.params.at("paintInvalidationReason").text("state_signal_mutated");
                e.cpu_layout_us = static_cast<uint64_t>(
                    std::max<int64_t>(0, ctx.params.at("cpuLayoutUs").number<int64_t>().value_or(0)));
                e.cpu_raster_us = static_cast<uint64_t>(
                    std::max<int64_t>(0, ctx.params.at("cpuRasterUs").number<int64_t>().value_or(0)));
                e.gpu_pass_us = static_cast<uint64_t>(
                    std::max<int64_t>(0, ctx.params.at("gpuPassUs").number<int64_t>().value_or(0)));
                e.atlas_bytes = static_cast<uint64_t>(
                    std::max<int64_t>(0, ctx.params.at("atlasBytes").number<int64_t>().value_or(0)));
                e.buffer_bytes = static_cast<uint64_t>(
                    std::max<int64_t>(0, ctx.params.at("bufferBytes").number<int64_t>().value_or(0)));
                bridge_state->dirty_entries.push_back(std::move(e));
                return {.handled = true,
                        .ok = true,
                        .result_json = "{\"ok\":true,\"recorded\":true}"};
            }

            if (ctx.method == "KovaDev.getRenderDiagnostics") {
                std::lock_guard<std::mutex> lock(bridge_state->mutex);
                // Hard contract (KOV-986): zero full-tree scan when disabled!
                if (!bridge_state->diagnostics_enabled) {
                    return {.handled = true,
                            .ok = true,
                            .result_json = "{\"enabled\":false,\"nodesScanned\":0,\"dirtyCount\":0,"
                                           "\"slowestBackendNodeId\":0,\"slowestTotalUs\":0,"
                                           "\"totalAttributedBytes\":0,\"entries\":[]}"};
                }
                int64_t slowest_id = 0;
                uint64_t slowest_us = 0;
                uint64_t total_bytes = 0;
                std::string entries_json = "[";
                for (size_t i = 0; i < bridge_state->dirty_entries.size(); ++i) {
                    if (i > 0) entries_json += ",";
                    const auto& e = bridge_state->dirty_entries[i];
                    const uint64_t tot_us = e.cpu_layout_us + e.cpu_raster_us + e.gpu_pass_us;
                    if (tot_us > slowest_us) {
                        slowest_us = tot_us;
                        slowest_id = e.backend_node_id;
                    }
                    total_bytes += e.atlas_bytes + e.buffer_bytes;
                    entries_json += "{\"backendNodeId\":" + std::to_string(e.backend_node_id) +
                                    ",\"instanceId\":" + json_quote(e.instance_id) +
                                    ",\"paintInvalidationReason\":" +
                                    json_quote(e.paint_invalidation_reason) +
                                    ",\"cpuLayoutUs\":" + std::to_string(e.cpu_layout_us) +
                                    ",\"cpuRasterUs\":" + std::to_string(e.cpu_raster_us) +
                                    ",\"gpuPassUs\":" + std::to_string(e.gpu_pass_us) +
                                    ",\"totalUs\":" + std::to_string(tot_us) +
                                    ",\"atlasBytes\":" + std::to_string(e.atlas_bytes) +
                                    ",\"bufferBytes\":" + std::to_string(e.buffer_bytes) + "}";
                }
                entries_json += "]";
                std::string res = "{\"enabled\":true";
                res += ",\"nodesScanned\":" + std::to_string(bridge_state->dirty_entries.size());
                res += ",\"dirtyCount\":" + std::to_string(bridge_state->dirty_entries.size());
                res += ",\"slowestBackendNodeId\":" + std::to_string(slowest_id);
                res += ",\"slowestTotalUs\":" + std::to_string(slowest_us);
                res += ",\"totalAttributedBytes\":" + std::to_string(total_bytes);
                res += ",\"entries\":" + entries_json + "}";
                return {.handled = true, .ok = true, .result_json = std::move(res)};
            }

            if (ctx.method == "KovaDev.queryVirtualRows") {
                const double scroll_y =
                    std::max(0.0, ctx.params.at("scrollY").number<double>().value_or(0.0));
                const double viewport_h =
                    std::max(1.0, ctx.params.at("viewportHeight").number<double>().value_or(120.0));
                const double row_h =
                    std::max(1.0, ctx.params.at("rowHeight").number<double>().value_or(18.0));
                const uint32_t total_rows = static_cast<uint32_t>(
                    std::max<int64_t>(0, ctx.params.at("totalRows").number<int64_t>().value_or(0)));
                const uint32_t overscan = static_cast<uint32_t>(
                    std::max<int64_t>(0, ctx.params.at("overscan").number<int64_t>().value_or(2)));
                const bool echo_protected = ctx.params.at("echoProtected").flag();
                const std::string row_prefix = ctx.params.at("rowPrefix").text("virtual_row_");

                uint32_t start_row = 0;
                uint32_t end_row = 0;
                if (total_rows > 0) {
                    const uint32_t raw_first = static_cast<uint32_t>(std::floor(scroll_y / row_h));
                    start_row = (raw_first > overscan) ? (raw_first - overscan) : 0u;
                    const uint32_t vis =
                        static_cast<uint32_t>(std::ceil(viewport_h / row_h)) + 1u + (overscan * 2u);
                    end_row = std::min<uint32_t>(total_rows, start_row + vis);
                }

                std::string rows_json = "[";
                for (uint32_t r = start_row; r < end_row; ++r) {
                    if (r > start_row) rows_json += ",";
                    const std::string txt =
                        echo_protected ? "[REDACTED]" : (row_prefix + std::to_string(r));
                    rows_json += "{\"rowIndex\":" + std::to_string(r) +
                                 ",\"y\":" + format_num(static_cast<double>(r) * row_h) +
                                 ",\"height\":" + format_num(row_h) +
                                 ",\"redacted\":" + (echo_protected ? "true" : "false") +
                                 ",\"text\":" + json_quote(txt) + "}";
                }
                rows_json += "]";
                std::string out = "{\"startRow\":" + std::to_string(start_row) +
                                  ",\"endRow\":" + std::to_string(end_row) +
                                  ",\"materializedCount\":" + std::to_string(end_row - start_row) +
                                  ",\"totalRows\":" + std::to_string(total_rows) +
                                  ",\"rows\":" + rows_json + "}";
                return {.handled = true, .ok = true, .result_json = std::move(out)};
            }

            if (ctx.method != "KovaDev.getNodeProvenance") {
                return {.handled = false};
            }
            auto* proc = session.active_process();
            if (!proc) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: no active process"};
            }
            const int64_t query_id =
                ctx.params.at("backendNodeId").number<int64_t>().value_or(0);
            if (query_id <= 0) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrInvalidRequest,
                        .error_message = "INVALID_REQUEST: integer backendNodeId required"};
            }
            const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
            auto it = std::find_if(nodes.begin(), nodes.end(),
                                   [&](const DevSceneNodeSnapshot& n) {
                                       return n.backend_node_id == query_id;
                                   });
            if (it == nodes.end()) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
            }

            const auto& n = *it;
            const auto& prov = n.provenance;
            std::string res = "{";
            res += "\"node_id\":" + json_quote("node_" + std::to_string(n.backend_node_id));
            res += ",\"backend_node_id\":" + std::to_string(n.backend_node_id);
            res += ",\"template_id\":" + json_quote(n.template_id);
            res += ",\"instance_id\":" + json_quote(n.instance_id);
            res += ",\"native_peer_id\":" + json_quote(n.native_peer_id);
            res += ",\"worktree_id\":" + json_quote(proc->config().worktree_id);
            res += ",\"worktree_root\":" + json_quote(proc->config().worktree_root);
            res += ",\"source_revision\":" +
                   json_quote(prov.build_source_revision.empty()
                                  ? proc->config().source_revision
                                  : prov.build_source_revision);
            res += ",\"build_identity\":" +
                   json_quote(prov.build_identity.empty()
                                  ? proc->config().build_identity
                                  : prov.build_identity);
            if (!prov.resolved || prov.relative_file.empty()) {
                res += ",\"status\":\"missing\",\"file\":null,\"line\":null,\"column\":null";
            } else {
                const auto mapped =
                    (std::filesystem::path(proc->config().worktree_root) / prov.relative_file)
                        .lexically_normal()
                        .string();
                res += ",\"status\":\"resolved\"";
                res += ",\"file\":" + json_quote(mapped);
                res += ",\"line\":" + std::to_string(prov.line > 0 ? prov.line : 1);
                res += ",\"column\":" + std::to_string(prov.column > 0 ? prov.column : 1);
                res += ",\"frozen_source_snippet\":" + json_quote(prov.frozen_snippet);
            }
            res += "}";
            return {.handled = true, .ok = true, .result_json = std::move(res)};
        });
}

} // namespace kova::dev
