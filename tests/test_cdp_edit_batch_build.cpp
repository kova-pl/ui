#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_edit_batch_build.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <string>

namespace {

using kova::common::Json;
using kova::common::JsonReader;
using namespace kova::dev;

void check(bool cond,
           std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

} // namespace

int main() {
    const auto tmp_base =
        std::filesystem::temp_directory_path() / "kova_kov616_cpp_unit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmp_base, ec);
    const auto wt_alpha = tmp_base / "wt_alpha";
    const auto wt_beta = tmp_base / "wt_beta";
    std::filesystem::create_directories(wt_alpha / "app");
    std::filesystem::create_directories(wt_alpha / "assets");
    std::filesystem::create_directories(wt_beta / "build_out");

    {
        std::ofstream(wt_alpha / "app" / "view.kova") << "package app\npub fn v() -> i32 { return 1 }\n";
        std::ofstream(wt_alpha / "app" / "theme.kova") << "package app\npub fn pad() -> i32 { return 8 }\n";
        std::ofstream(wt_alpha / "assets" / "palette.json") << "{\"accent\":\"#2563eb\"}\n";
    }

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_f1_alpha_0001";
    cfg.worktree_root = wt_alpha.string();
    cfg.profile_dir = (tmp_base / "state" / "wt_f1_alpha_0001" / "run_f1_01" / "profile").string();
    cfg.app_name = "KovaEditBatchApp";
    cfg.application_run_id = "run_f1_01";
    cfg.source_revision = "src_boot_v0";
    cfg.build_identity = "bld_boot_v0";
    cfg.run_token = "tok_f1_01";
    cfg.window_width = 520;
    cfg.window_height = 360;

    DevSession session(cfg.worktree_id, cfg.worktree_root, cfg.app_name,
                       []() { return create_gtk4_dev_host_adapter(); });
    std::string err;
    check(session.launch(cfg, &err), "launch failed: " + err);

    CdpRouter router(session);
    install_cdp_dom_ax_handlers(router);
    CdpNativeCaptureManager capture_mgr(session);
    install_cdp_native_capture_handlers(router, capture_mgr);
    CdpObservationBarrierManager barrier_mgr(session, capture_mgr, 16);
    install_cdp_observation_barrier_handlers(router, barrier_mgr);
    CdpEditBatchBuildManager build_mgr(session, barrier_mgr, "x86_64-kova-dev", "kova-ui-abi-v1");
    install_cdp_edit_batch_build_handlers(router, build_mgr);

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string sid;
    const uint64_t ctl = router.connect_page_client(tid, "controller", &sid, &err);
    check(ctl != 0, "connect_page_client failed");

    // 1. Multi-file partial/missing edit MUST be rejected without disturbing active build!
    EditBatchSubmitSpec partial_spec;
    partial_spec.batch_id = "b_partial";
    partial_spec.declared_files = {"app/view.kova", "app/missing_helper.kova"};
    partial_spec.target_triple = "x86_64-kova-dev";
    const auto r_partial = build_mgr.submit_edit_batch(partial_spec);
    check(r_partial.stage == "rejected");
    check(r_partial.rejection_code == "INCOMPLETE_MULTI_FILE_BATCH");
    check(build_mgr.active_build_identity() == "bld_boot_v0");

    // 2. Atomic multi-file snapshot freeze: mutating disk AFTER submit MUST NOT change frozen digest!
    EditBatchSubmitSpec b1;
    b1.batch_id = "b_multi_ok_1";
    b1.expected_base_revision = "src_boot_v0";
    b1.declared_files = {"app/view.kova", "app/theme.kova"};
    b1.resource_relative_path = "assets/palette.json";
    b1.target_triple = "x86_64-kova-dev";
    b1.abi_tag = "kova-ui-abi-v1";
    b1.config_fingerprint = "cfg_debug_v1";
    const auto sub1 = build_mgr.submit_edit_batch(b1);
    check(sub1.stage == "submitted");
    check(sub1.frozen_files.size() == 2);
    check(!sub1.frame_refreshed);

    // Mutate disk while "compile" is running
    {
        std::ofstream(wt_alpha / "app" / "view.kova") << "package app\npub fn v() -> i32 { return 999 }\n";
    }
    check(sub1.frozen_files[1].content.find("return 1") != std::string::npos);

    // Complete artifact #1 -> stage is `artifact_ready`, frame_refreshed MUST still be FALSE!
    ArtifactCompletionSpec comp1;
    comp1.batch_seq = sub1.batch_seq;
    comp1.input_snapshot_digest = sub1.input_snapshot_digest;
    comp1.build_identity = "bld_f1_v1";
    comp1.target_triple = "x86_64-kova-dev";
    comp1.abi_tag = "kova-ui-abi-v1";
    comp1.writable_output_path = (wt_alpha / "build_out" / "bld_f1_v1.kview").string();
    comp1.compile_ok = true;
    comp1.compile_ms = 6.4;
    const auto rdy1 = build_mgr.complete_build_artifact(comp1);
    check(rdy1.stage == "artifact_ready");
    check(!rdy1.frame_refreshed, "compile completion must NEVER claim frame_refreshed!");

    // Load WITHOUT compose_frame -> stage is `artifact_loaded`, frame_refreshed STILL FALSE!
    const auto load_only = build_mgr.load_ready_batches(/*compose_frame=*/false, tid, sid);
    check(load_only.loaded_count == 1);
    check(!load_only.frame_refreshed, "artifact_loaded alone must not claim frame_refreshed!");
    check(build_mgr.active_build_identity() == "bld_f1_v1");

    // 3. Out-of-order async build guard + pending ordinary build coalescing + frame composition!
    // Submit seq A (slow ordinary), seq B (checkpoint), seq C (ordinary), seq D (newest fast)
    auto make_sub = [&](std::string id, std::string val, std::string cfg_fp, bool cp) {
        EditBatchSubmitSpec s;
        s.batch_id = std::move(id);
        s.declared_files = {"app/view.kova", "app/theme.kova"};
        s.inline_contents["app/view.kova"] = "package app\npub fn v() -> i32 { return " + val + " }\n";
        s.resource_relative_path = "assets/palette.json";
        s.target_triple = "x86_64-kova-dev";
        s.abi_tag = "kova-ui-abi-v1";
        s.config_fingerprint = std::move(cfg_fp);
        s.is_checkpoint = cp;
        return build_mgr.submit_edit_batch(s);
    };

    const auto s_slow = make_sub("b_slow_older", "2", "cfg_debug_v1", false);
    const auto s_cp = make_sub("b_checkpoint", "3", "cfg_debug_v1", true);
    const auto s_mid = make_sub("b_mid_coalesce", "4", "cfg_debug_v1", false);
    const auto s_new = make_sub("b_newest", "5", "cfg_debug_v2_opt", false);
    // Config difference MUST produce a distinct input_snapshot_digest
    check(s_mid.input_snapshot_digest != s_new.input_snapshot_digest);

    for (const auto* sub : {&s_cp, &s_mid, &s_new}) {
        ArtifactCompletionSpec c;
        c.batch_seq = sub->batch_seq;
        c.input_snapshot_digest = sub->input_snapshot_digest;
        c.target_triple = "x86_64-kova-dev";
        c.abi_tag = "kova-ui-abi-v1";
        c.writable_output_path = (wt_alpha / "build_out" / (sub->batch_id + ".kview")).string();
        c.compile_ok = true;
        c.compile_ms = 4.2;
        const auto cr = build_mgr.complete_build_artifact(c);
        check(cr.stage == "artifact_ready");
    }

    // Load with compose_frame=true: `s_mid` (ordinary) MUST be coalesced, `s_cp` (checkpoint) and
    // `s_new` (latest) MUST be loaded & composed (`frame_refreshed == true`, `compose_frame_ms > 0`)!
    const auto sum_composed = build_mgr.load_ready_batches(/*compose_frame=*/true, tid, sid);
    check(sum_composed.coalesced_count == 1);
    check(sum_composed.loaded_count == 2);
    check(sum_composed.frame_refreshed);
    check(sum_composed.total_compose_frame_ms > 0.0);
    check(build_mgr.active_source_revision() == s_new.source_revision);

    // Now the slow older build `s_slow` finishes OUT OF ORDER -> MUST be rejected!
    ArtifactCompletionSpec c_late;
    c_late.batch_seq = s_slow.batch_seq;
    c_late.input_snapshot_digest = s_slow.input_snapshot_digest;
    c_late.build_identity = "bld_stale_overwrite_attempt";
    c_late.target_triple = "x86_64-kova-dev";
    c_late.abi_tag = "kova-ui-abi-v1";
    c_late.compile_ok = true;
    c_late.compile_ms = 45.0;
    const auto r_late = build_mgr.complete_build_artifact(c_late);
    check(r_late.stage == "rejected");
    check(r_late.rejection_code == "SUPERSEDED_OLDER_BATCH");
    check(build_mgr.active_build_identity() != "bld_stale_overwrite_attempt");

    // 4. Stale expected_base_revision, foreign worktree writable output, ABI mismatch, & compile failure
    EditBatchSubmitSpec bad_base = b1;
    bad_base.expected_base_revision = "src_boot_v0"; // stale!
    check(build_mgr.submit_edit_batch(bad_base).rejection_code == "EXPECTED_BASE_MISMATCH");

    const auto s_foreign = make_sub("b_foreign_wt", "6", "cfg_debug_v1", false);
    ArtifactCompletionSpec c_foreign;
    c_foreign.batch_seq = s_foreign.batch_seq;
    c_foreign.input_snapshot_digest = s_foreign.input_snapshot_digest;
    c_foreign.target_triple = "x86_64-kova-dev";
    c_foreign.abi_tag = "kova-ui-abi-v1";
    c_foreign.writable_output_path = (wt_beta / "build_out" / "stolen.kview").string();
    c_foreign.foreign_writable_root = wt_beta.string();
    check(build_mgr.complete_build_artifact(c_foreign).rejection_code ==
          "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED");

    const auto s_err = make_sub("b_syntax_err", "7", "cfg_debug_v1", false);
    const std::string prev_valid_bld = build_mgr.active_build_identity();
    ArtifactCompletionSpec c_err;
    c_err.batch_seq = s_err.batch_seq;
    c_err.input_snapshot_digest = s_err.input_snapshot_digest;
    c_err.target_triple = "x86_64-kova-dev";
    c_err.abi_tag = "kova-ui-abi-v1";
    c_err.compile_ok = false;
    c_err.compile_ms = 3.5;
    c_err.diagnostics = {"app/view.kova:2:18: error: type mismatch"};
    const auto r_err = build_mgr.complete_build_artifact(c_err);
    check(r_err.rejection_code == "COMPILE_FAILED");
    check(build_mgr.active_build_identity() == prev_valid_bld, "compile error must keep LKG build!");

    // 5. Verify CDP wire command `KovaDev.getEditBatchBuildTrace`
    const auto batch_msg = router.handle_message(
        ctl, "{\"id\":1,\"sessionId\":\"" + sid +
                 "\",\"method\":\"KovaDev.getEditBatchBuildTrace\",\"params\":{}}");
    const Json trace_resp = JsonReader(batch_msg.reply).read();
    check(!trace_resp.at("result").at("compileCompleteMeansFrameRefreshed").flag());
    size_t trace_cnt = 0;
    for (const auto item : trace_resp.at("result").at("trace").items()) {
        (void)item;
        ++trace_cnt;
    }
    check(trace_cnt >= 6);

    session.shutdown();
    std::filesystem::remove_all(tmp_base, ec);
    std::cout << "[PASS] kova_cdp_edit_batch_build_tests (KOV-616)\n";
    return 0;
}
