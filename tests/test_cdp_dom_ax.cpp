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

void test_dom_ax_identity_geometry_provenance_diagnostics_and_redaction() {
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
    auto call_raw = [&](std::string method, std::string params_json = "{}") -> std::string {
        const int id = next_id++;
        return router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params_json + "}").reply;
    };
    auto call = [&](std::string method, std::string params_json = "{}") -> Json {
        return JsonReader(call_raw(std::move(method), std::move(params_json))).read();
    };

    // 1. DOM.getDocument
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

    std::vector<Json> buttons;
    collect_by_role(doc1.at("result").at("root"), "button", buttons);
    check(buttons.size() == 1);
    const int64_t btn_bid = buttons[0].at("backendNodeId").number<int64_t>().value();

    // 2. Build-bound provenance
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

    // 3. Clip & Reorder list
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
    check(std::fabs(q_last_after[1] - q_first_before[1]) < 1e-3);

    // 4. Scroll & clip + DPI scaling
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
    check(scrolled_out.at("error").at("code").number<int>() == -32003);
    check(call("KovaDev.dispatch", "{\"action\":\"scroll.set_y\",\"payload\":\"0\"}")
              .at("result")
              .present());

    // 5. Node deletion + slot reuse + missing provenance
    check(call("KovaDev.dispatch",
               "{\"action\":\"list.delete_first_and_append\",\"payload\":\"untracked:DynamicRow6\"}")
              .at("result")
              .present());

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

    const auto doc2 = call("DOM.getDocument");
    std::vector<Json> rows2;
    collect_by_role(doc2.at("result").at("root"), "listitem", rows2);
    check(rows2.size() == 6);
    const int64_t appended_bid = rows2.back().at("backendNodeId").number<int64_t>().value();

    const auto missing_prov =
        call("KovaDev.getNodeProvenance",
             "{\"backendNodeId\":" + std::to_string(appended_bid) + "}")
            .at("result");
    check(missing_prov.at("status").text() == "missing");
    check(missing_prov.at("file").is_null());

    // 6. Accessibility.getFullAXTree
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
    int64_t input_bid = 0;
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
            input_bid = n.at("backendDOMNodeId").number<int64_t>().value_or(0);
            check(n.at("value").at("value").text() == "AX Value Check");
            for (const auto p : n.at("properties").items()) {
                if (p.at("name").text() == "focused" && p.at("value").at("value").flag()) {
                    saw_focused_input = true;
                }
            }
        }
    }
    check(saw_disabled_btn && saw_focused_input && input_bid > 0);

    // 7. KOV-986: Zero-overhead disabled render diagnostics, O(dirty) component attribution,
    //    on-demand virtual row windowing, and mandatory [REDACTED] secret/password masking!
    const auto diag_off = call("KovaDev.getRenderDiagnostics").at("result");
    check(!diag_off.at("enabled").flag());
    check(diag_off.at("nodesScanned").number<int>().value_or(-1) == 0);
    // Recording while disabled does nothing (zero collection overhead)
    check(!call("KovaDev.recordDirtyRenderSample",
                "{\"backendNodeId\":" + std::to_string(btn_bid) + ",\"cpuRasterUs\":500}")
               .at("result")
               .at("recorded")
               .flag());

    // Enable diagnostics + mark input_bid as protected password/secret field
    check(call("KovaDev.configureRenderDiagnostics",
               "{\"enabled\":true,\"protectedBackendNodeIds\":[" + std::to_string(input_bid) + "]}")
              .at("result")
              .at("enabled")
              .flag());
    (void)call("KovaDev.recordDirtyRenderSample",
               "{\"backendNodeId\":" + std::to_string(btn_bid) +
                   ",\"instanceId\":\"inst_btn_0\",\"paintInvalidationReason\":\"state_signal_mutated\","
                   "\"cpuLayoutUs\":45,\"cpuRasterUs\":110,\"gpuPassUs\":75,"
                   "\"atlasBytes\":65536,\"bufferBytes\":8192}");
    (void)call("KovaDev.recordDirtyRenderSample",
               "{\"backendNodeId\":" + std::to_string(input_bid) +
                   ",\"instanceId\":\"inst_secret_input\",\"paintInvalidationReason\":\"glyph_atlas_upload\","
                   "\"cpuLayoutUs\":60,\"cpuRasterUs\":380,\"gpuPassUs\":190,"
                   "\"atlasBytes\":131072,\"bufferBytes\":16384}");

    const auto diag_on = call("KovaDev.getRenderDiagnostics").at("result");
    check(diag_on.at("enabled").flag());
    check(diag_on.at("nodesScanned").number<int>().value_or(0) == 2); // O(dirty), NOT full tree!
    check(diag_on.at("slowestBackendNodeId").number<int64_t>().value_or(0) == input_bid);
    check(diag_on.at("slowestTotalUs").number<int>().value_or(0) == 630);
    check(diag_on.at("totalAttributedBytes").number<int>().value_or(0) == (65536 + 8192 + 131072 + 16384));

    // Enter a secret token into input_bid and verify ZERO plaintext leakage across DOM & AX!
    check(call("KovaDev.dispatch",
               "{\"action\":\"input.set_text\",\"payload\":\"ghp_TopSecretToken_998877\"}")
              .at("result")
              .present());
    const std::string dom_redacted_raw = call_raw("DOM.getDocument");
    const std::string ax_redacted_raw = call_raw("Accessibility.getFullAXTree");
    const std::string ax_partial_raw =
        call_raw("Accessibility.getPartialAXTree",
                 "{\"backendNodeId\":" + std::to_string(input_bid) + "}");
    const auto ax_partial_redacted = JsonReader(ax_partial_raw).read().at("result");
    check(dom_redacted_raw.find("ghp_TopSecretToken_998877") == std::string::npos);
    check(ax_redacted_raw.find("ghp_TopSecretToken_998877") == std::string::npos);
    check(ax_partial_raw.find("ghp_TopSecretToken_998877") == std::string::npos);
    check(ax_partial_redacted.at("nodes").items()[0].at("value").at("value").text() == "[REDACTED]");

    // Lazy virtual rows for TerminalView / native island scroll window (10,000 rows -> only ~11 materialized!)
    const auto vrows = call(
        "KovaDev.queryVirtualRows",
        "{\"scrollY\":360.0,\"viewportHeight\":108.0,\"rowHeight\":18.0,"
        "\"totalRows\":10000,\"overscan\":2,\"echoProtected\":false}").at("result");
    check(vrows.at("startRow").number<int>().value_or(-1) == 18);
    check(vrows.at("materializedCount").number<int>().value_or(999) <= 12);

    const auto vrows_masked = call(
        "KovaDev.queryVirtualRows",
        "{\"scrollY\":0.0,\"viewportHeight\":54.0,\"rowHeight\":18.0,"
        "\"totalRows\":50,\"overscan\":0,\"echoProtected\":true}").at("result");
    check(vrows_masked.at("rows").items()[0].at("text").text() == "[REDACTED]");

    // Unsupported CSS / DOM mutation methods return -32601.
    check(call("DOM.setAttributeValue").at("error").at("code").number<int>() == -32601);
    check(call("CSS.getComputedStyleForNode").at("error").at("code").number<int>() == -32601);

    (void)router.shutdown_session();
    std::filesystem::remove_all(wt_dir);
}

} // namespace

int main() {
    test_dom_ax_identity_geometry_provenance_diagnostics_and_redaction();
    std::cout << "kova_cdp_dom_ax_tests: all checks passed\n";
    return 0;
}
