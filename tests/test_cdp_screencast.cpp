#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_screencast.hpp"
#include "kova/dev/cdp_targeted_input.hpp"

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

void test_change_driven_screencast_backpressure_coalescing_and_disconnect_cleanup() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov614_screencast_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir);

    DevSession session(
        "wt_6140000000000001",
        wt_dir.string(),
        "KovaScreencastApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6140000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_sc_gen1_0001";
    cfg.source_revision = "614cafe";
    cfg.build_identity = "bld_61400000000000016140000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19414;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_sc_0123456789";
    cfg.pid = 9141;
    cfg.start_time_ns = 9141000;
    cfg.window_width = 360;
    cfg.window_height = 260;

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
    CdpScreencastManager sc_mgr(session, router, capture_mgr);
    install_cdp_screencast_handlers(router, sc_mgr);

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string sid;
    const uint64_t cid = router.connect_page_client(tid, "controller", &sid, &err);
    check(cid != 0 && !sid.empty(), err);

    int next_id = 1;
    auto call_batch = [&](std::string method, std::string params = "{}") -> CdpWireBatch {
        const int id = next_id++;
        return router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params + "}");
    };

    // 1. Page.startScreencast with maxUnackedFrames=2 immediately emits initial Page.screencastFrame (#1)!
    const auto start_b = call_batch("Page.startScreencast",
                                    "{\"format\":\"png\",\"maxUnackedFrames\":2}");
    check(JsonReader(start_b.reply).read().at("result").is_object());
    check(start_b.events.size() == 1);
    const auto ev1 = JsonReader(start_b.events[0].json_payload).read();
    check(ev1.at("method").text() == "Page.screencastFrame");
    check(ev1.at("sessionId").text() == sid);
    const int64_t fseq1 = ev1.at("params").at("sessionId").number<int64_t>().value_or(0);
    check(fseq1 >= 1);
    check(ev1.at("params").at("metadata").at("deviceWidth").number<int>().value_or(0) == 360);

    // 2. Idle pump with ZERO scene changes emits ZERO frames!
    const auto idle_events = sc_mgr.pump_all_active_streams();
    check(idle_events.empty(), "idle scene must not emit duplicate screencast frames");
    check(sc_mgr.session_metrics(sid).unchanged_skips == 1u);

    // 3. Mutate #1 -> emits frame #2 (unacked_count hits maxUnackedFrames=2!).
    (void)call_batch("KovaDev.dispatch", "{\"action\":\"button.click\"}");
    const auto mut1_events = sc_mgr.pump_all_active_streams();
    check(mut1_events.size() == 1);
    const int64_t fseq2 = JsonReader(mut1_events[0].json_payload)
                              .read()
                              .at("params")
                              .at("sessionId")
                              .number<int64_t>()
                              .value_or(0);
    check(fseq2 > fseq1);
    check(sc_mgr.session_metrics(sid).unacked_count == 2u);
    check(sc_mgr.session_metrics(sid).last_damage_width > 0 &&
          sc_mgr.session_metrics(sid).last_damage_width <= 180);

    // 4. Slow client backpressure: mutate #2 and #3 WITHOUT ACKing fseq1/fseq2 ->
    //    0 frames emitted while window is full; both updates coalesce into 1 pending dirty state!
    const auto last_captured_revision = capture_mgr.last_receipt().state_revision;
    (void)call_batch("KovaDev.dispatch", "{\"action\":\"button.click\"}");
    check(sc_mgr.pump_all_active_streams().empty());
    (void)call_batch("KovaDev.dispatch", "{\"action\":\"button.click\"}");
    check(sc_mgr.pump_all_active_streams().empty());
    const auto bp_m = sc_mgr.session_metrics(sid);
    check(bp_m.unacked_count == 2u);
    check(bp_m.coalesced_dirty_pending);
    check(bp_m.backpressure_coalesced == 2u);
    check(bp_m.frames_emitted == 2u);
    check(capture_mgr.last_receipt().state_revision == last_captured_revision,
          "a full ACK window must not capture on the CDP host thread");

    // 5. Client sends Page.screencastFrameAck for fseq1 -> immediately flushes ONE coalesced latest frame (#3)!
    const auto ack1_b = call_batch("Page.screencastFrameAck",
                                   "{\"sessionId\":" + std::to_string(fseq1) + "}");
    check(JsonReader(ack1_b.reply).read().at("result").is_object());
    check(ack1_b.events.size() == 1, "ACK freeing backpressure slot must flush coalesced frame");
    const auto after_ack_m = sc_mgr.session_metrics(sid);
    check(!after_ack_m.coalesced_dirty_pending);
    check(after_ack_m.frames_emitted == 3u);
    check(after_ack_m.frames_acked == 1u);
    check(after_ack_m.unacked_count == 2u); // fseq2 + fseq3
    check(capture_mgr.last_receipt().state_revision == session.active_process()->state_revision(),
          "the freed slot must capture the latest revision");

    // 6. Disconnect automatically stops screencast stream and frees unacked set!
    check(sc_mgr.active_stream_count() == 1u);
    (void)router.disconnect_client(cid);
    check(sc_mgr.active_stream_count() == 0u);
    check(!sc_mgr.session_metrics(sid).active);
    check(sc_mgr.session_metrics(sid).unacked_count == 0u);
}

} // namespace

int main() {
    test_change_driven_screencast_backpressure_coalescing_and_disconnect_cleanup();
    std::cout << "kova_cdp_screencast_tests: all checks passed\n";
    return 0;
}
