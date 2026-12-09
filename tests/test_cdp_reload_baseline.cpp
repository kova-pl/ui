#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <source_location>
#include <string>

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

void test_reload_preserve_refresh_fixture_and_lkg_recovery() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov618_reload_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir);

    DevSession session(
        "wt_6180000000000001",
        wt_dir.string(),
        "KovaReloadBaselineApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6180000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_reload_gen1_0001";
    cfg.source_revision = "1fad97c";
    cfg.build_identity = "bld_lkg0000000000001lkg0000000000001";
    cfg.profile_dir = (wt_dir / "profile_g1").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19501;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_reload_0123456789";
    cfg.pid = 9101;
    cfg.start_time_ns = 9101000;

    std::string err;
    check(session.launch(cfg, &err), err);

    CdpRouter router(session);
    DevReloadBaselineManager reload_mgr(session, router);
    install_cdp_reload_baseline_handlers(router, reload_mgr);

    const uint64_t cid = router.connect_browser_client("run_reload_gen1_0001", &err);
    check(cid != 0);
    const std::string main_tid_g1 = session.active_process()->live_windows().front().target_id;
    const auto att = router.handle_message(
        cid,
        "{\"id\":1,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid_g1 + "\"}}");
    std::string sid = JsonReader(att.reply).read().at("result").at("sessionId").text();

    int next_id = 2;
    auto call = [&](std::string method, std::string params_json = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params_json + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. Cross-worktree fixture registration MUST be rejected!
    const auto xwt_fx = call(
        "KovaDev.registerFixture",
        "{\"fixtureId\":\"foreign_fx\",\"worktreeId\":\"wt_9999999999999999\"}");
    check(xwt_fx.at("error").at("code").number<int>() == -32001);

    // Register controlled fixture in current worktree and enter it repeatedly.
    check(call("KovaDev.registerFixture",
               "{\"fixtureId\":\"checkout_form\",\"entryRoute\":\"/checkout\","
               "\"initialClicks\":3,\"initialInputText\":\"Alice\",\"initialScrollY\":24,"
               "\"initialPopupOpen\":true}")
              .at("result")
              .at("registered")
              .flag());

    const auto entered = call("KovaDev.enterFixture", "{\"fixtureId\":\"checkout_form\"}").at("result");
    check(entered.at("stateReset").flag() == true);
    check(entered.at("sideEffectsRolledBack").flag() == false);
    check(entered.at("imeEphemeralPreserved").flag() == false);

    auto snap = session.active_process()->app_snapshot(main_tid_g1);
    check(snap.button_clicks == 3 && snap.input_text == "Alice" && snap.scroll_y == 24.0f && snap.popup_open);

    // Record a DOM backendNodeId BEFORE user mutation & Page.reload.
    const auto doc_before = call("DOM.getDocument").at("result").at("root");
    const int64_t root_bid_before =
        doc_before.at("children").items().front().at("backendNodeId").number<int64_t>().value();

    // Mutate state away from fixture, then call standard CDP Page.reload -> restores fixture & invalidates old node!
    check(call("KovaDev.dispatch", "{\"action\":\"button.click\"}").at("result").present());
    check(call("KovaDev.dispatch", "{\"action\":\"input.set_text\",\"payload\":\"MutatedDirty\"}")
              .at("result")
              .present());
    check(session.active_process()->app_snapshot(main_tid_g1).button_clicks == 4);

    const auto reload_reply = call("Page.reload");
    check(reload_reply.at("result").is_object());
    snap = session.active_process()->app_snapshot(main_tid_g1);
    check(snap.button_clicks == 3 && snap.input_text == "Alice" && snap.scroll_y == 24.0f,
          "Page.reload must deterministically reset to controlled fixture baseline");

    // Pre-reload backendNodeId MUST be invalidated (-32002)!
    check(call("DOM.getBoxModel", "{\"backendNodeId\":" + std::to_string(root_bid_before) + "}")
              .at("error")
              .at("code")
              .number<int>() == -32002);

    // 2. State-preserving dev refresh vs compile failure vs incompatible schema refusal!
    check(call("KovaDev.dispatch", "{\"action\":\"button.click\"}").at("result").present());
    check(call("KovaDev.dispatch", "{\"action\":\"input.set_text\",\"payload\":\"KeepMeAcrossEpoch\"}")
              .at("result")
              .present());

    // Compile failure does NOT corrupt running build or state.
    const auto bad_compile = call(
        "KovaDev.refreshPreserveState",
        "{\"sourceRevision\":\"bad0000\",\"buildIdentity\":\"bld_bad0000000000000bad0000000000000\","
        "\"compileVerified\":false}");
    check(bad_compile.at("error").at("code").number<int>() == -32001);
    check(session.active_process()->config().build_identity ==
          "bld_lkg0000000000001lkg0000000000001");

    // Compatible refresh advances code_epoch to 2 and preserves stateReset=false!
    const auto preserved = call(
        "KovaDev.refreshPreserveState",
        "{\"sourceRevision\":\"2222bbb\",\"buildIdentity\":\"bld_good222222222222good222222222222\","
        "\"compileVerified\":true,\"stateSchemaCompatible\":true}")
                               .at("result");
    check(preserved.at("stateReset").flag() == false);
    check(preserved.at("codeEpoch").number<int>() == 2);
    snap = session.active_process()->app_snapshot(main_tid_g1);
    check(snap.button_clicks == 4 && snap.input_text == "KeepMeAcrossEpoch");

    // Incompatible schema WITHOUT allowResetFallback MUST refuse (-32001) rather than silently losing state!
    const auto incompat_refused = call(
        "KovaDev.refreshPreserveState",
        "{\"sourceRevision\":\"3333ccc\",\"buildIdentity\":\"bld_inc3333333333333inc3333333333333\","
        "\"compileVerified\":true,\"stateSchemaCompatible\":false,\"allowResetFallback\":false}");
    check(incompat_refused.at("error").at("code").number<int>() == -32001);
    snap = session.active_process()->app_snapshot(main_tid_g1);
    check(snap.button_clicks == 4 && snap.input_text == "KeepMeAcrossEpoch");

    // 3. Startup crash/failure during clean restart -> automatically recovers Last-Known-Good (LKG) build!
    DevArtifactUpdateSpec crash_spec;
    crash_spec.source_revision = "dead999";
    crash_spec.build_identity = "bld_dead999999999999dead999999999999";
    crash_spec.compile_verified = true;
    crash_spec.state_schema_compatible = false;
    crash_spec.allow_reset_fallback = true;
    crash_spec.simulate_startup_failure = true;

    std::vector<CdpOutboundEvent> events;
    const auto lkg_res = reload_mgr.clean_restart(crash_spec, "checkout_form", &events);
    check(!lkg_res.ok && lkg_res.fell_back_to_lkg && lkg_res.state_reset &&
          !lkg_res.side_effects_rolled_back);
    check(lkg_res.active_build_identity == "bld_good222222222222good222222222222");

    // Old run/target/session from generation 1 are invalidated (-32002), while reconnecting to recovered LKG works!
    check(call("DOM.getDocument").at("error").at("code").number<int>() == -32002);

    const std::string recovered_tid = session.active_process()->live_windows().front().target_id;
    check(recovered_tid != main_tid_g1);
    const auto att_rec = router.handle_message(
        cid,
        "{\"id\":99,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + recovered_tid + "\"}}");
    sid = JsonReader(att_rec.reply).read().at("result").at("sessionId").text();
    check(!sid.empty());

    const auto rec_snap = session.active_process()->app_snapshot(recovered_tid);
    check(rec_snap.button_clicks == 3 && rec_snap.input_text == "Alice");

    (void)router.shutdown_session();
    std::filesystem::remove_all(wt_dir);
}

} // namespace

int main() {
    test_reload_preserve_refresh_fixture_and_lkg_recovery();
    std::cout << "kova_cdp_reload_baseline_tests: all checks passed\n";
    return 0;
}
