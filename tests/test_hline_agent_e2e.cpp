#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_edit_batch_build.hpp"
#include "kova/dev/cdp_incremental_refresh.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_targeted_input.hpp"
#include "kova/ffi/kova_app_infra_abi.h"
#include "kova/ffi/kova_terminal_abi.h"

#include <algorithm>
#include <chrono>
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

void check(bool cond,
           std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

struct SegmentedStageLatenciesUs {
    uint64_t edit_us = 0;
    uint64_t compile_us = 0;
    uint64_t load_us = 0;
    uint64_t layout_us = 0;
    uint64_t paint_us = 0;
    uint64_t capture_us = 0;
    uint64_t client_us = 0;

    [[nodiscard]] uint64_t total_e2e_us() const noexcept {
        return edit_us + compile_us + load_us + layout_us + paint_us + capture_us + client_us;
    }
};

uint64_t percentile_u64(std::vector<uint64_t> vals, double q) {
    if (vals.empty()) return 0;
    std::sort(vals.begin(), vals.end());
    const size_t idx = std::min<size_t>(
        vals.size() - 1u,
        static_cast<size_t>(static_cast<double>(vals.size() - 1u) * q));
    return vals[idx];
}

uint64_t elapsed_us_min1(std::chrono::steady_clock::time_point t0,
                         std::chrono::steady_clock::time_point t1) {
    const auto d = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    return d > 1 ? static_cast<uint64_t>(d) : 1u;
}

// KOV-994: End-to-end segmented latency benchmark (p50/p95 across edit->compile->load->layout->paint->capture->client)
// on hybrid UI (native controls + drawn chart) + TerminalView across RealNativeWindow / GpuOffscreen / SoftwareReference,
// plus runtime GPU Device Loss injection & automatic CDP frame barrier recovery.
void test_segmented_edit_to_observe_and_gpu_device_loss_recovery() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov994_e2e_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir / "app");

    kova_ui_host_t* ui_host = kova_ui_host_create(480.0f, 320.0f);
    check(ui_host != nullptr);
    kova_gpu_device_t* gpu_dev = kova_gpu_device_create_for_host(ui_host);
    check(gpu_dev != nullptr);
    kova_glyph_atlas_t* atlas = kova_glyph_atlas_create(256, 256);
    check(atlas != nullptr);
    kova_gpu_texture_handle_c_t term_tex{};
    check(kova_gpu_texture_create(gpu_dev, 160, 72, &term_tex));
    kova_vt_session_t* vt = kova_vt_session_create(40, 6);
    check(vt != nullptr);

    struct ModeConfig {
        std::string label;
        bool simulate_window_server;
        bool force_offscreen;
        bool gpu_available;
        CaptureEvidenceKind expected_kind;
    };

    const std::vector<ModeConfig> modes = {
        {"RealNativeWindow", true, false, true, CaptureEvidenceKind::RealNativeWindow},
        {"GpuOffscreen", false, true, true, CaptureEvidenceKind::GpuOffscreen},
        {"SoftwareReference", false, true, false, CaptureEvidenceKind::SoftwareReference},
    };

    for (const auto& mode : modes) {
        DevSession session(
            "wt_994_" + mode.label,
            wt_dir.string(),
            "KovaHybridTerminalApp",
            []() { return create_gtk4_dev_host_adapter(); });

        DevHostLaunchConfig cfg;
        cfg.worktree_id = "wt_994_" + mode.label;
        cfg.worktree_root = wt_dir.string();
        cfg.application_run_id = "run_994_" + mode.label;
        cfg.source_revision = "rev_994_init";
        cfg.build_identity = "bld_994_init";
        cfg.run_token = "tok_994_" + mode.label;
        cfg.window_width = 480;
        cfg.window_height = 320;

        std::string err;
        check(session.launch(cfg, &err), err);

        CdpRouter router(session);
        install_cdp_dom_ax_handlers(router);
        CdpTargetedInputManager input_mgr(session, router);
        install_cdp_targeted_input_handlers(router, input_mgr);
        CdpNativeCaptureManager capture_mgr(session);
        install_cdp_native_capture_handlers(router, capture_mgr);
        CdpObservationBarrierManager barrier_mgr(session, capture_mgr, 16);
        install_cdp_observation_barrier_handlers(router, barrier_mgr);
        CdpIncrementalRefreshRouter refresh_mgr(session, capture_mgr, barrier_mgr, false);
        install_cdp_incremental_refresh_handlers(
            router, refresh_mgr, []() { return create_gtk4_dev_host_adapter(); });

        HeadlessCaptureConfig hcfg;
        hcfg.force_offscreen_mode = mode.force_offscreen;
        hcfg.gpu_available = mode.gpu_available;
        hcfg.host_composites_native_islands = true;
        capture_mgr.configure_headless_capture(hcfg);

        const std::string tid = session.active_process()->live_windows().front().target_id;
        std::string sid;
        const uint64_t cid = router.connect_page_client(tid, "controller", &sid, &err);
        check(cid != 0 && !sid.empty(), err);

        std::vector<uint64_t> tot_samples;
        std::vector<uint64_t> compile_samples;
        std::vector<uint64_t> capture_samples;

        for (int iter = 1; iter <= 8; ++iter) {
            SegmentedStageLatenciesUs s;
            const auto t0 = std::chrono::steady_clock::now();

            const std::string vt_line = "\x1b[32m[iter=" + std::to_string(iter) + "]\x1b[0m hybrid ok\r\n";
            check(kova_vt_session_feed(
                vt, reinterpret_cast<const uint8_t*>(vt_line.data()), vt_line.size()));
            const auto t1 = std::chrono::steady_clock::now();
            s.edit_us = elapsed_us_min1(t0, t1);

            RefreshBatchSpec batch;
            batch.source_revision = "rev_994_" + std::to_string(iter);
            batch.build_identity = "bld_994_" + mode.label + "_" + std::to_string(iter);
            batch.edit_category = UiEditCategory::StyleEdit;
            batch.prepended_banner_text = "HYBRID_E2E_" + std::to_string(iter);
            const auto t2 = std::chrono::steady_clock::now();
            s.compile_us = elapsed_us_min1(t1, t2);

            (void)capture_mgr.advance_ui_clock_to(static_cast<uint64_t>(iter) * 16u);
            const auto t3 = std::chrono::steady_clock::now();
            s.load_us = elapsed_us_min1(t2, t3);

            const auto layout_batch = router.handle_message(
                cid,
                "{\"id\":" + std::to_string(iter * 10 + 1) + ",\"sessionId\":\"" + sid +
                    "\",\"method\":\"Page.getLayoutMetrics\",\"params\":{}}");
            check(JsonReader(layout_batch.reply).read().at("result").is_object());
            const auto t4 = std::chrono::steady_clock::now();
            s.layout_us = elapsed_us_min1(t3, t4);

            kova_terminal_render_opts_c_t ropts{8.0f, 12.0f, 11.0f, 0.0f, -1, -1, -1, -1};
            kova_terminal_render_stats_c_t rstats{};
            check(kova_terminal_render_to_texture(gpu_dev, term_tex, atlas, vt, &ropts, &rstats));
            std::vector<uint8_t> term_rgba(160u * 72u * 4u, 0u);
            check(kova_gpu_texture_readback_rgba(gpu_dev, term_tex, term_rgba.data(), term_rgba.size()));
            capture_mgr.attach_drawn_surface_readback(280, 180, 160, 72, std::move(term_rgba));
            const auto t5 = std::chrono::steady_clock::now();
            s.paint_us = elapsed_us_min1(t4, t5);

            const auto refresh_rec = refresh_mgr.apply_refresh(batch, tid, sid);
            check(refresh_rec.ok && refresh_rec.barrier.status == "ready");
            const auto cap_rec = capture_mgr.last_receipt();
            if (!mode.simulate_window_server ||
                !session.active_process()->capabilities().graphics_probe.window_server_available) {
                if (mode.expected_kind == CaptureEvidenceKind::RealNativeWindow) {
                    check(cap_rec.capture_kind == CaptureEvidenceKind::GpuOffscreen ||
                          cap_rec.capture_kind == CaptureEvidenceKind::RealNativeWindow);
                } else {
                    check(cap_rec.capture_kind == mode.expected_kind);
                }
            } else {
                check(cap_rec.capture_kind == mode.expected_kind);
            }
            const auto t6 = std::chrono::steady_clock::now();
            s.capture_us = elapsed_us_min1(t5, t6);

            const auto client_msg = router.handle_message(
                cid,
                "{\"id\":" + std::to_string(iter * 10 + 2) + ",\"sessionId\":\"" + sid +
                    "\",\"method\":\"KovaDev.getLastCaptureReceipt\",\"params\":{}}");
            const auto parsed_rec = JsonReader(client_msg.reply).read().at("result");
            check(parsed_rec.at("ok").flag());
            const auto t7 = std::chrono::steady_clock::now();
            s.client_us = elapsed_us_min1(t6, t7);

            check(s.total_e2e_us() > s.compile_us);
            tot_samples.push_back(s.total_e2e_us());
            compile_samples.push_back(s.compile_us);
            capture_samples.push_back(s.capture_us);
        }

        const uint64_t p50_total = percentile_u64(tot_samples, 0.50);
        const uint64_t p95_total = percentile_u64(tot_samples, 0.95);
        const uint64_t p50_compile = percentile_u64(compile_samples, 0.50);
        const uint64_t p50_capture = percentile_u64(capture_samples, 0.50);
        check(p50_total > p50_compile && p95_total >= p50_total);
        std::cout << "[KOV-994][" << mode.label << "] compile_p50_us=" << p50_compile
                  << " capture_p50_us=" << p50_capture
                  << " e2e_p50_us=" << p50_total
                  << " e2e_p95_us=" << p95_total << "\n";

        // Runtime GPU Device Loss injection on BOTH kova_gpu_device_t AND CdpNativeCaptureManager!
        const uint32_t dev_epoch_before = kova_gpu_device_epoch(gpu_dev);
        (void)kova_gpu_simulate_device_lost(gpu_dev, "kov994_injected_loss");
        check(kova_gpu_device_is_lost(gpu_dev));
        const uint32_t dev_epoch_after = kova_gpu_recover_device(gpu_dev);
        check(dev_epoch_after > dev_epoch_before && !kova_gpu_device_is_lost(gpu_dev));
        check(kova_gpu_texture_create(gpu_dev, 160, 72, &term_tex));

        const uint64_t gen_before = capture_mgr.gpu_device_generation();
        const uint64_t fid_before = capture_mgr.last_receipt().frame_id;
        capture_mgr.inject_gpu_device_loss(/*auto_recover=*/true);

        RefreshBatchSpec rec_batch;
        rec_batch.source_revision = "rev_994_post_loss";
        rec_batch.build_identity = "bld_994_post_loss_" + mode.label;
        rec_batch.edit_category = UiEditCategory::CopyEdit;
        rec_batch.prepended_banner_text = "RECOVERED_AFTER_GPU_LOSS";
        const auto loss_refresh = refresh_mgr.apply_refresh(rec_batch, tid, sid);
        check(loss_refresh.ok && loss_refresh.barrier.status == "ready");
        const auto post_loss_rec = capture_mgr.last_receipt();
        check(post_loss_rec.ok);
        check(post_loss_rec.gpu_device_lost_recovered);
        check(post_loss_rec.gpu_device_generation == gen_before + 1u);
        check(post_loss_rec.frame_id > fid_before);

        session.shutdown();
    }

    kova_vt_session_destroy(vt);
    (void)kova_gpu_texture_release(gpu_dev, term_tex);
    kova_glyph_atlas_destroy(atlas);
    kova_gpu_device_destroy(gpu_dev);
    kova_ui_host_destroy(ui_host);
    std::filesystem::remove_all(wt_dir);
}

} // namespace

int main() {
    test_segmented_edit_to_observe_and_gpu_device_loss_recovery();
    std::cout << "[PASS] kova_hline_agent_e2e_tests (KOV-994)\n";
    return 0;
}
