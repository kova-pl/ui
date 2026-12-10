#include "kova/common/json.hpp"
#include "kova/dev/cdp_client_compat.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_screencast.hpp"
#include "kova/dev/cdp_targeted_input.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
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

void test_observation_barrier_exact_vs_latest_checkpoint_coherence_and_bounded_ring() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov617_barrier_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir / "app");
    {
        std::ofstream out(wt_dir / "app" / "dev_view.kova");
        for (int i = 1; i <= 40; ++i) out << "// line " << i << "\n";
    }

    DevSession session(
        "wt_6170000000000001",
        wt_dir.string(),
        "KovaBarrierApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6170000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_barrier_gen1_0001";
    cfg.source_revision = "6170001";
    cfg.build_identity = "bld_61700000000000016170000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19417;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_barrier_0123456789";
    cfg.pid = 9171;
    cfg.start_time_ns = 9171000;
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
    CdpClientCompatFacade compat(session, router);
    install_cdp_client_compat_handlers(router, compat);
    CdpObservationBarrierManager barrier_mgr(session, capture_mgr, /*max_ring_size=*/6);
    install_cdp_observation_barrier_handlers(router, barrier_mgr);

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

    // 1. Rapid edit burst [B (non-checkpoint), C_ckpt (isCheckpoint=true), D (latest, continuousAnimation=true)]:
    //    - B MUST be recorded as `superseded` (never spoofed as D!),
    //    - C_ckpt MUST NOT be dropped (materialized with its own frame_id & envelope!),
    //    - D MUST unblock immediately on first committed frame despite continuousAnimation=true!
    const std::string bld_b = "bld_bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const std::string bld_c = "bld_cccccccccccccccccccccccccccccccc";
    const std::string bld_d = "bld_dddddddddddddddddddddddddddddddd";

    const auto pub = call(
        "KovaDev.publishBuildBatch",
        "{\"batches\":["
        "{\"sourceRevision\":\"6170002\",\"buildIdentity\":\"" + bld_b + "\",\"isCheckpoint\":false},"
        "{\"sourceRevision\":\"6170003\",\"buildIdentity\":\"" + bld_c + "\",\"isCheckpoint\":true},"
        "{\"sourceRevision\":\"6170004\",\"buildIdentity\":\"" + bld_d + "\",\"isCheckpoint\":false,\"continuousAnimation\":true}"
        "]}");
    check(pub.at("result").at("published").is_array());

    // Query exact_build for B -> explicitly reports status=="superseded", NEVER spoofing D as B!
    const auto wait_b =
        call("KovaDev.waitForFrameBarrier",
             "{\"mode\":\"exact_build\",\"buildIdentity\":\"" + bld_b + "\"}")
            .at("result");
    check(wait_b.at("build_identity").text() == bld_b);
    check(wait_b.at("status").text() == "superseded");
    check(wait_b.at("envelope").at("outcomes").at("code_applied").text() == "superseded");

    // Query exact_build for checkpoint C_ckpt -> preserved & ready!
    const auto wait_c =
        call("KovaDev.waitForFrameBarrier",
             "{\"mode\":\"exact_build\",\"buildIdentity\":\"" + bld_c + "\"}")
            .at("result");
    check(wait_c.at("build_identity").text() == bld_c);
    check(wait_c.at("status").text() == "ready" && wait_c.at("is_checkpoint").flag());
    check(wait_c.at("envelope").at("schema").text() == "kova.ui.observation_envelope.v1");

    // Query latest -> returns D immediately without blocking on continuousAnimation!
    const auto wait_latest = call("KovaDev.waitForFrameBarrier", "{\"mode\":\"latest\"}").at("result");
    check(wait_latest.at("build_identity").text() == bld_d);
    check(wait_latest.at("continuous_animation").flag());
    check(wait_latest.at("status").text() == "ready");
    check(wait_latest.at("envelope").at("coherence_mode").text() == "atomic");

    // Non-existent exact_build returns -32007 FRAME_BARRIER_TIMEOUT!
    const auto missing = call(
        "KovaDev.waitForFrameBarrier",
        "{\"mode\":\"exact_build\",\"buildIdentity\":\"bld_ffffffffffffffffffffffffffffffff\"}");
    check(missing.at("error").at("code").number<int>() == -32007);

    // 2. Bounded coherence retry: 2 transient desync attempts within maxCoherenceRetries=3 recovers as `non_atomic_verified`!
    const std::string bld_e = "bld_eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    const auto pub_e = call(
        "KovaDev.publishBuildBatch",
        "{\"sourceRevision\":\"6170005\",\"buildIdentity\":\"" + bld_e +
            "\",\"maxCoherenceRetries\":3,\"simulateDesyncAttempts\":2}");
    const auto wait_e =
        call("KovaDev.waitForFrameBarrier",
             "{\"mode\":\"exact_build\",\"buildIdentity\":\"" + bld_e + "\"}")
            .at("result");
    check(wait_e.at("status").text() == "ready");
    check(wait_e.at("coherence_retries").number<int>() == 2);
    check(wait_e.at("coherence_mode").text() == "non_atomic_verified");

    // Exhausting maxCoherenceRetries=1 with simulateDesyncAttempts=3 fails with -32007 FRAME_BARRIER_TIMEOUT!
    const std::string bld_f = "bld_99999999999999999999999999999999";
    (void)call("KovaDev.publishBuildBatch",
               "{\"sourceRevision\":\"6170006\",\"buildIdentity\":\"" + bld_f +
                   "\",\"maxCoherenceRetries\":1,\"simulateDesyncAttempts\":3}");
    const auto wait_f = call("KovaDev.waitForFrameBarrier",
                             "{\"mode\":\"exact_build\",\"buildIdentity\":\"" + bld_f + "\"}");
    check(wait_f.at("error").at("code").number<int>() == -32007);

    // 3. Bounded ring buffer cap (max_ring_size=6): push 5 more builds -> history size stays strictly == 6!
    for (int i = 0; i < 5; ++i) {
        const std::string bi = "bld_1234567890abcdef1234567890abcde" + std::to_string(i);
        (void)call("KovaDev.publishBuildBatch",
                   "{\"sourceRevision\":\"617001" + std::to_string(i) +
                       "\",\"buildIdentity\":\"" + bi + "\"}");
    }
    check(barrier_mgr.history_snapshot().size() == 6u,
          "observation barrier ring buffer must stay bounded");
}

} // namespace

int main() {
    test_observation_barrier_exact_vs_latest_checkpoint_coherence_and_bounded_ring();
    std::cout << "kova_cdp_observation_barrier_tests: all checks passed\n";
    return 0;
}
