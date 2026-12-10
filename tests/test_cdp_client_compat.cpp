#include "kova/common/json.hpp"
#include "kova/dev/cdp_client_compat.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_targeted_input.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <string>
#include <vector>

namespace {

using namespace kova::dev;
using kova::common::Json;
using kova::common::JsonReader;

void check(bool cond, std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

std::string get_attr(const Json& dom_node, std::string_view key) {
    const auto attrs = dom_node.at("attributes");
    if (!attrs.is_array()) return {};
    std::vector<std::string> items;
    for (const auto item : attrs.items()) items.push_back(item.text());
    for (size_t i = 0; i + 1 < items.size(); i += 2) {
        if (items[i] == key) return items[i + 1];
    }
    return {};
}

void find_by_role(const Json& node, std::string_view role, std::vector<Json>& out) {
    if (get_attr(node, "data-kova-role") == role) out.push_back(node);
    if (node.at("children").is_array()) {
        for (const auto ch : node.at("children").items()) find_by_role(ch, role, out);
    }
}

void test_pinned_client_compat_subset_and_forbidden_js_rejection() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov615_compat_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir);

    DevSession session(
        "wt_6150000000000001",
        wt_dir.string(),
        "KovaCompatApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6150000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_compat_gen1_0001";
    cfg.source_revision = "615feed";
    cfg.build_identity = "bld_61500000000000016150000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19415;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_compat_0123456789";
    cfg.pid = 9151;
    cfg.start_time_ns = 9151000;

    std::string err;
    check(session.launch(cfg, &err), err);

    CdpRouter router(session);
    install_cdp_dom_ax_handlers(router);
    DevReloadBaselineManager reload_mgr(session, router);
    install_cdp_reload_baseline_handlers(router, reload_mgr);
    CdpTargetedInputManager input_mgr(session, router);
    install_cdp_targeted_input_handlers(router, input_mgr);
    CdpNativeCaptureManager capture_mgr(session);
    install_cdp_native_capture_handlers(router, capture_mgr);
    CdpClientCompatFacade compat(session, router);
    install_cdp_client_compat_handlers(router, compat);

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string sid;
    const uint64_t cid = router.connect_page_client(tid, "controller", &sid, &err);
    check(cid != 0 && !sid.empty(), err);

    int next_id = 1;
    auto call = [&](std::string method, std::string params = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. Domain enable/disable lifecycle & Page.getFrameTree
    for (const char* m : {"Page.enable", "DOM.enable", "Accessibility.enable", "Runtime.enable"}) {
        check(call(m).at("result").is_object());
    }
    check(compat.is_domain_enabled(sid, "Page") && compat.is_domain_enabled(sid, "Runtime"));
    const auto ftree = call("Page.getFrameTree").at("result").at("frameTree").at("frame");
    check(ftree.at("id").text() == tid);
    check(ftree.at("mimeType").text() == "application/x-kova-native-ui");

    // 2. Scroll-aware DOM.getContentQuads + DOM.focus + insertText!
    const auto doc = call("DOM.getDocument").at("result").at("root");
    std::vector<Json> inputs, rows;
    find_by_role(doc, "textbox", inputs);
    find_by_role(doc, "listitem", rows);
    check(inputs.size() == 1 && rows.size() == 6);
    const int64_t input_bid = inputs[0].at("backendNodeId").number<int64_t>().value();
    const int64_t row0_bid = rows[1].at("backendNodeId").number<int64_t>().value();

    const auto q_before = call("DOM.getContentQuads",
                               "{\"backendNodeId\":" + std::to_string(row0_bid) + "}")
                              .at("result")
                              .at("quads");
    check(q_before.is_array());
    double y0_before = 0.0;
    for (const auto quad : q_before.items()) {
        std::vector<double> pts;
        for (const auto v : quad.items()) pts.push_back(v.number<double>().value());
        y0_before = pts[1];
    }
    (void)call("KovaDev.dispatch", "{\"action\":\"scroll.set_y\",\"payload\":\"10\"}");
    const auto q_after = call("DOM.getContentQuads",
                              "{\"backendNodeId\":" + std::to_string(row0_bid) + "}")
                             .at("result")
                             .at("quads");
    double y0_after = 0.0;
    for (const auto quad : q_after.items()) {
        std::vector<double> pts;
        for (const auto v : quad.items()) pts.push_back(v.number<double>().value());
        y0_after = pts[1];
    }
    check(std::fabs((y0_before - y0_after) - 10.0) < 1e-3,
          "DOM.getContentQuads must reflect live scroll offset");

    check(call("DOM.focus", "{\"backendNodeId\":" + std::to_string(input_bid) + "}")
              .at("result")
              .is_object());
    check(call("Input.insertText", "{\"text\":\"_focused\"}").at("result").is_object());
    check(session.active_process()->app_snapshot(tid).input_text == "initial_focused");

    // 3. Generation-bound DOM.resolveNode -> Runtime.getProperties -> Runtime.releaseObject!
    const auto resolved = call("DOM.resolveNode",
                               "{\"backendNodeId\":" + std::to_string(input_bid) + "}")
                              .at("result")
                              .at("object");
    const std::string oid = resolved.at("objectId").text();
    check(!oid.empty() && compat.live_remote_object_count() == 1u);

    const auto props = call("Runtime.getProperties", "{\"objectId\":\"" + oid + "\"}")
                           .at("result")
                           .at("result");
    bool saw_val = false;
    for (const auto p : props.items()) {
        if (p.at("name").text() == "value" &&
            p.at("value").at("value").text() == "initial_focused") {
            saw_val = true;
        }
    }
    check(saw_val);

    check(call("Runtime.releaseObject", "{\"objectId\":\"" + oid + "\"}").at("result").is_object());
    check(compat.live_remote_object_count() == 0u);
    check(call("Runtime.getProperties", "{\"objectId\":\"" + oid + "\"}")
              .at("error")
              .at("code")
              .number<int>() == -32002);

    // Resolve another objectId, then Page.reload -> underlying node generation bumps -> getProperties fails (-32002)!
    const std::string oid_pre_reload =
        call("DOM.resolveNode", "{\"backendNodeId\":" + std::to_string(input_bid) + "}")
            .at("result")
            .at("object")
            .at("objectId")
            .text();
    check(call("Page.reload").at("result").is_object());
    check(call("Runtime.getProperties", "{\"objectId\":\"" + oid_pre_reload + "\"}")
              .at("error")
              .at("code")
              .number<int>() == -32002);

    // 4. Strict rejection of browser-only JS/navigation commands (-32601)!
    for (const char* forbidden : {"Runtime.evaluate", "Runtime.callFunctionOn", "Page.navigate",
                                  "CSS.getComputedStyleForNode", "Network.enable"}) {
        check(call(forbidden, "{}").at("error").at("code").number<int>() == -32601);
    }

    (void)router.disconnect_client(cid);
    check(compat.live_remote_object_count() == 0u);
    check(!compat.is_domain_enabled(sid, "Page"));
}

} // namespace

int main() {
    test_pinned_client_compat_subset_and_forbidden_js_rejection();
    std::cout << "kova_cdp_client_compat_tests: all checks passed\n";
    return 0;
}
