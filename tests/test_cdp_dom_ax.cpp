#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_router.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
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
    for (const auto item : attrs.items()) {
        items.push_back(item.text());
    }
    for (size_t i = 0; i + 1 < items.size(); i += 2) {
        if (items[i] == key) return items[i + 1];
    }
    return {};
}

void collect_by_role(const Json& dom_node, std::string_view role, std::vector<Json>& out) {
    if (get_attr(dom_node, "data-kova-role") == role) {
        out.push_back(dom_node);
    }
    if (dom_node.at("children").is_array()) {
        for (const auto ch : dom_node.at("children").items()) {
            collect_by_role(ch, role, out);
        }
    }
}

void test_dom_ax_identity_geometry_and_provenance() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov608_dom_ax_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir / "app");
    const auto src_file = wt_dir / "app" / "dev_view.kova";
    {
        std::ofstream out(src_file);
        for (int line = 1; line <= 40; ++line) {
            if (line == 18) {
                out << "        Button(\"IncrementButton\") { onClick: increment } // V1_BUILD_LINE_18\n";
            } else if (line == 30) {
                out << "            ListItem(key: row.id) // V1_BUILD_LINE_30\n";
            } else {
                out << "// kova line " << line << "\n";
            }
        }
    }

    DevSession session(
        "wt_6080000000000001",
        wt_dir.string(),
        "KovaDomAxApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6080000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_domax_gen1_0001";
    cfg.source_revision = "ad731cb";
    cfg.build_identity = "bld_60800000000000016080000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19401;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_domax_0123456789";
    cfg.pid = 8801;
    cfg.start_time_ns = 8801000;

    std::string err;
    check(session.launch(cfg, &err), err);

    CdpRouter router(session);
    install_cdp_dom_ax_handlers(router);

    const uint64_t cid = router.connect_browser_client("run_domax_gen1_0001", &err);
    check(cid != 0, err);
    const std::string main_tid = session.active_process()->live_windows().front().target_id;
    const auto att = router.handle_message(
        cid,
        "{\"id\":1,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid + "\"}}");
    const std::string sid = JsonReader(att.reply).read().at("result").at("sessionId").text();
    check(!sid.empty());

    int next_id = 2;
    auto call = [&](std::string method, std::string params_json = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params_json + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. DOM.getDocument: shared template instances have identical template_id but distinct instance_id & backendNodeId.
    const auto doc1 = call("DOM.getDocument");
    check(doc1.at("result").at("root").at("nodeName").text() == "#document");
    std::vector<Json> rows1;
    collect_by_role(doc1.at("result").at("root"), "listitem", rows1);
    check(rows1.size() == 6);

    std::set<std::string> row_instances;
    std::set<int64_t> row_backend_ids;
    for (const auto& r : rows1) {
        check(get_attr(r, "data-kova-template-id") == "tpl_list_row");
        row_instances.insert(get_attr(r, "data-kova-instance-id"));
        row_backend_ids.insert(r.at("backendNodeId").number<int64_t>().value_or(0));
    }
    check(row_instances.size() == 6 && row_backend_ids.size() == 6);

    const int64_t first_row_bid = rows1[0].at("backendNodeId").number<int64_t>().value();
    const int64_t last_row_bid = rows1[5].at("backendNodeId").number<int64_t>().value();
    const uint32_t first_row_slot = static_cast<uint32_t>(first_row_bid & 0xFFFFFu);

    std::vector<Json> buttons;
    collect_by_role(doc1.at("result").at("root"), "button", buttons);
    check(buttons.size() == 1);
    const int64_t btn_bid = buttons[0].at("backendNodeId").number<int64_t>().value();

    // 2. Build-bound provenance: editing workspace file on disk MUST NOT corrupt historical build provenance!
    {
        std::ofstream out(src_file, std::ios::trunc);
        out << "// COMPLETELY REWRITTEN WORKSPACE FILE AFTER BUILD\n";
    }
    const auto btn_prov = call("KovaDev.getNodeProvenance",
                               "{\"backendNodeId\":" + std::to_string(btn_bid) + "}").at("result");
    check(btn_prov.at("status").text() == "resolved");
    check(btn_prov.at("source_revision").text() == "ad731cb");
    check(btn_prov.at("build_identity").text() == "bld_60800000000000016080000000000001");
    check(btn_prov.at("line").number<int>() == 18);
    check(btn_prov.at("frozen_source_snippet").text().find("V1_BUILD_LINE_18") != std::string::npos);

    // 3. Clip & Reorder list:
    // Row 0 (y=0..28) is visible inside the 120px scroll container; Row 5 (y=140..168) is initially clipped out (-32003)!
    const auto box_first_before =
        call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(first_row_bid) + "}")
            .at("result")
            .at("model");
    check(box_first_before.present());
    const auto box_last_clipped =
        call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}");
    check(box_last_clipped.at("error").at("code").number<int>() == -32003);

    std::vector<double> q_first_before;
    for (const auto v : box_first_before.at("content").items()) {
        q_first_before.push_back(v.number<double>().value());
    }
    check(q_first_before.size() == 8);

    // Reverse list -> Row 5 moves to index 0 (top of scroll container) and becomes visible at Row 0's exact y!
    check(call("KovaDev.dispatch", "{\"action\":\"list.reorder_reverse\"}").at("result").present());

    const auto box_last_after =
        call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}")
            .at("result")
            .at("model");
    check(box_last_after.present());
    std::vector<double> q_last_after;
    for (const auto v : box_last_after.at("content").items()) {
        q_last_after.push_back(v.number<double>().value());
    }
    check(q_last_after.size() == 8);
    check(std::fabs(q_last_after[1] - q_first_before[1]) < 1e-3,
          "reordered last row should now sit at top of scroll container");

    // 4. Scroll & clip + DPI scaling: scrolling y=40 shifts top row out of clip (-32003)!
    const auto scaled_box = call(
        "DOM.getBoxModel",
        "{\"backendNodeId\":" + std::to_string(last_row_bid) + ",\"deviceScaleFactor\":2.0}")
                                .at("result")
                                .at("model");
    check(std::fabs(scaled_box.at("width").number<double>().value() - 600.0) < 1e-3);

    check(call("KovaDev.dispatch", "{\"action\":\"scroll.set_y\",\"payload\":\"40\"}")
              .at("result")
              .present());
    const auto scrolled_out =
        call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}");
    check(scrolled_out.at("error").at("code").number<int>() == -32003,
          "28px top row scrolled by 40px must be COORDINATE_OUT_OF_CLIP (-32003)");
    check(call("KovaDev.dispatch", "{\"action\":\"scroll.set_y\",\"payload\":\"0\"}")
              .at("result")
              .present());

    // 5. Node deletion + slot reuse + missing provenance:
    // Currently `last_row_bid` is at index 0 after reverse. Delete it and append an untracked row!
    const uint32_t victim_slot = static_cast<uint32_t>(last_row_bid & 0xFFFFFu);
    (void)first_row_slot;
    check(call("KovaDev.dispatch",
               "{\"action\":\"list.delete_first_and_append\",\"payload\":\"untracked:DynamicRow6\"}")
              .at("result")
              .present());

    // Old handle `last_row_bid` MUST fail with -32002 even if its underlying NodeId slot was reused!
    check(call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}")
              .at("error")
              .at("code")
              .number<int>() == -32002);
    check(call("Accessibility.getPartialAXTree",
               "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}")
              .at("error")
              .at("code")
              .number<int>() == -32002);
    check(call("KovaDev.getNodeProvenance",
               "{\"backendNodeId\":" + std::to_string(last_row_bid) + "}")
              .at("error")
              .at("code")
              .number<int>() == -32002);

    // Inspect new row -> verify missing provenance sets status="missing" and file=null (no guessing!).
    const auto doc2 = call("DOM.getDocument");
    std::vector<Json> rows2;
    collect_by_role(doc2.at("result").at("root"), "listitem", rows2);
    check(rows2.size() == 6);
    const int64_t appended_bid = rows2.back().at("backendNodeId").number<int64_t>().value();
    check(appended_bid != last_row_bid);
    const uint32_t appended_slot = static_cast<uint32_t>(appended_bid & 0xFFFFFu);
    (void)victim_slot;
    (void)appended_slot;

    const auto missing_prov =
        call("KovaDev.getNodeProvenance",
             "{\"backendNodeId\":" + std::to_string(appended_bid) + "}")
            .at("result");
    check(missing_prov.at("status").text() == "missing");
    check(missing_prov.at("file").is_null());
    check(missing_prov.at("line").is_null());
    check(missing_prov.at("column").is_null());

    // 6. Accessibility.getFullAXTree reflects role, name, value, disabled, focused; no fake CSS methods.
    check(call("KovaDev.dispatch", "{\"action\":\"control.set_enabled\",\"payload\":\"button:false\"}")
              .at("result")
              .present());
    check(call("KovaDev.dispatch", "{\"action\":\"control.focus\",\"payload\":\"input\"}")
              .at("result")
              .present());
    check(call("KovaDev.dispatch", "{\"action\":\"input.set_text\",\"payload\":\"AX Value Check\"}")
              .at("result")
              .present());

    const auto ax = call("Accessibility.getFullAXTree").at("result").at("nodes");
    check(ax.is_array() && ax.items().size() >= 10);
    bool saw_disabled_btn = false;
    bool saw_focused_input = false;
    for (const auto n : ax.items()) {
        if (n.at("name").at("value").text() == "IncrementButton") {
            for (const auto p : n.at("properties").items()) {
                if (p.at("name").text() == "disabled" && p.at("value").at("value").flag()) {
                    saw_disabled_btn = true;
                }
            }
        }
        if (n.at("name").at("value").text() == "DevTextInput") {
            check(n.at("value").at("value").text() == "AX Value Check");
            for (const auto p : n.at("properties").items()) {
                if (p.at("name").text() == "focused" && p.at("value").at("value").flag()) {
                    saw_focused_input = true;
                }
            }
        }
    }
    check(saw_disabled_btn && saw_focused_input);

    // Unsupported CSS / DOM mutation methods return -32601.
    check(call("DOM.setAttributeValue").at("error").at("code").number<int>() == -32601);
    check(call("CSS.getComputedStyleForNode").at("error").at("code").number<int>() == -32601);

    (void)router.shutdown_session();
    std::filesystem::remove_all(wt_dir);
}

} // namespace

int main() {
    test_dom_ax_identity_geometry_and_provenance();
    std::cout << "kova_cdp_dom_ax_tests: all checks passed\n";
    return 0;
}
