#include "kova/common/json.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdlib>
#include <iostream>
#include <source_location>
#include <string>

namespace {

using namespace kova::dev;
using kova::common::JsonReader;

void check(bool cond, std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

DevHostLaunchConfig make_config(std::string wt_id,
                                std::string wt_root,
                                std::string run_id,
                                uint16_t port) {
    DevHostLaunchConfig cfg;
    cfg.worktree_id = std::move(wt_id);
    cfg.worktree_root = std::move(wt_root);
    cfg.app_name = "KovaDevSample";
    cfg.application_run_id = std::move(run_id);
    cfg.source_revision = "7f9ce94";
    cfg.build_identity = "bld_0123456789abcdef0123456789abcdef";
    cfg.profile_dir = "/tmp/kova-profile-" + cfg.application_run_id;
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = port;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_0123456789abcdef";
    cfg.pid = 4242;
    cfg.start_time_ns = 123456789;
    return cfg;
}

void test_conservative_capability_matrix() {
    // Case 1: macOS WITH active WindowServer — still must NOT claim background_non_intrusive
    // because KOV-605 (UIR-02) has not verified background capture/input yet.
    const GraphicsSessionProbe ws_present{
        .is_macos_platform = true,
        .window_server_available = true,
        .detail = "macos_window_server_console_session",
    };
    const auto cap_present = DevHostCapabilityManifest::conservative_macos(ws_present);
    check(cap_present.product.rfind("KovaUI/", 0) == 0, "must report real KovaUI product");
    check(cap_present.product.find("Chrome") == std::string::npos, "must never spoof Chrome");
    check(!cap_present.full_browser_compatible);
    check(cap_present.graphics_session_dependency == GraphicsSessionDependency::WindowServerRequired);
    check(cap_present.query_capability("background_non_intrusive_capture") ==
          CapabilityStatus::Unsupported);
    check(cap_present.query_capability("background_non_intrusive_input") ==
          CapabilityStatus::Unsupported);
    check(!cap_present.is_background_non_intrusive("background_non_intrusive_capture"));
    check(!cap_present.is_background_non_intrusive("background_non_intrusive_input"));
    check(!cap_present.is_background_non_intrusive("foreground_window_capture"));
    check(cap_present.query_capability("no_window_server_hidden_window") ==
          CapabilityStatus::Unsupported);
    check(cap_present.query_capability("nonexistent_future_capability") ==
          CapabilityStatus::Unsupported);

    // Case 2: macOS WITHOUT WindowServer — cannot claim hidden-window or foreground capture.
    const GraphicsSessionProbe ws_absent{
        .is_macos_platform = true,
        .window_server_available = false,
        .detail = "macos_no_window_server_session",
    };
    const auto cap_absent = DevHostCapabilityManifest::conservative_macos(ws_absent);
    check(cap_absent.graphics_session_dependency == GraphicsSessionDependency::WindowServerRequired);
    check(cap_absent.query_capability("foreground_window_capture") ==
          CapabilityStatus::Unsupported);
    check(cap_absent.query_capability("no_window_server_hidden_window") ==
          CapabilityStatus::Unsupported);

    const auto parsed = JsonReader(cap_present.to_json()).read();
    check(parsed.is_object());
    check(parsed.at("full_browser_compatible").flag() == false);
    check(parsed.at("graphics_session_dependency").text() == "window_server_required");
    check(parsed.at("capabilities")
              .at("background_non_intrusive_capture")
              .at("status")
              .text() == "unsupported");
}

void test_session_restart_invalidates_old_handles_and_callbacks() {
    DevSession session(
        "wt_aaaaaaaaaaaaaaaa",
        "/tmp/wt_alpha",
        "KovaDevSample",
        []() { return std::make_unique<HeadlessDevHostAdapter>(false); });

    std::string err;
    check(session.launch(make_config("wt_aaaaaaaaaaaaaaaa", "/tmp/wt_alpha", "run_gen1_alpha001", 19001),
                         &err),
          err);
    check(session.current_generation() == 1);
    check(session.restart_count() == 0);

    auto* proc1 = session.active_process();
    check(proc1 != nullptr && proc1->state() == DevHostLifecycleState::Ready);
    check(proc1->live_window_count() == 1);
    check(proc1->live_native_window_count() == 1);

    const std::string main_target_g1 = proc1->live_windows().front().target_id;
    auto popup_g1 = proc1->open_window("Inspector Popup", WindowKind::NativePopup);
    check(popup_g1.has_value());
    check(proc1->live_window_count() == 2);

    auto sess_g1 = proc1->attach_cdp_session(main_target_g1, "controller");
    check(sess_g1.has_value());
    check(sess_g1->cdp_session_id != proc1->config().application_run_id);

    int callback_hits = 0;
    const uint64_t cb_id = proc1->register_window_callback(
        main_target_g1, [&](std::string_view) { callback_hits += 1; });
    check(cb_id != 0 && proc1->live_callback_count() == 1);

    // Valid dispatch in generation 1 succeeds and triggers callback.
    HostMessageEnvelope valid_g1{
        .application_run_id = "run_gen1_alpha001",
        .target_id = main_target_g1,
        .cdp_session_id = sess_g1->cdp_session_id,
        .process_generation = 1,
        .method = "button.click",
        .payload = "",
    };
    const auto ok_res = session.dispatch(valid_g1);
    check(ok_res.ok && callback_hits == 1);
    check(proc1->app_snapshot(main_target_g1).button_clicks == 1);

    // Unverified background capture/input must return CAPABILITY_UNSUPPORTED (-32001).
    HostMessageEnvelope bg_req = valid_g1;
    bg_req.method = "background.capture";
    const auto bg_res = session.dispatch(bg_req);
    check(!bg_res.ok && bg_res.cdp_error_code == -32001 &&
          bg_res.error_code == "CAPABILITY_UNSUPPORTED");

    // Closing popup window purges only popup resources.
    check(proc1->close_window(popup_g1->target_id));
    check(proc1->live_window_count() == 1);
    check(proc1->live_native_window_count() == 1);

    // Verify manifest JSON parses and separates application_run_id != cdp_session_id.
    const auto manifest = JsonReader(proc1->manifest_json()).read();
    check(manifest.at("schema").text() == "kova.ui.dev_session_manifest.v1");
    check(manifest.at("full_browser_compatible").flag() == false);
    check(manifest.at("identity").at("application_run_id").text() == "run_gen1_alpha001");

    // Restart process -> generation 2!
    check(session.restart(make_config("wt_aaaaaaaaaaaaaaaa", "/tmp/wt_alpha", "run_gen2_alpha002", 19002),
                          &err),
          err);
    check(session.current_generation() == 2);
    check(session.restart_count() == 1);
    check(session.is_retired_run_id("run_gen1_alpha001"));

    // All old messages, target_id, and cdp_session_id from generation 1 MUST fail with -32002.
    const auto stale_run = session.dispatch(valid_g1);
    check(!stale_run.ok && stale_run.cdp_error_code == -32002 &&
          stale_run.error_code == "STALE_TARGET_OR_SESSION");

    HostMessageEnvelope stale_target{
        .application_run_id = "run_gen2_alpha002",
        .target_id = main_target_g1,
        .cdp_session_id = "",
        .process_generation = 2,
        .method = "button.click",
    };
    const auto stale_tgt_res = session.dispatch(stale_target);
    check(!stale_tgt_res.ok && stale_tgt_res.cdp_error_code == -32002);
    check(callback_hits == 1, "retired generation callbacks must never fire after restart");

    auto* proc2 = session.active_process();
    check(proc2 != nullptr && proc2->live_callback_count() == 0);
    check(proc2->live_window_count() == 1);

    // Shutdown leaves zero orphan windows, sessions, or callbacks.
    session.shutdown();
    check(session.active_process() == nullptr);
}

void test_failure_path_tears_down_cleanly() {
    auto proc = std::make_unique<DevHostProcess>(
        make_config("wt_bbbbbbbbbbbbbbbb", "/tmp/wt_beta", "run_fail_beta001", 19003),
        1,
        std::make_unique<HeadlessDevHostAdapter>(false));
    check(proc->start());
    check(proc->mark_ready());
    const auto main_id = proc->live_windows().front().target_id;
    check(proc->register_window_callback(main_id, [](std::string_view) {}) != 0);
    check(proc->live_window_count() == 1 && proc->live_callback_count() == 1);

    proc->mark_failed("simulated_graphics_device_lost");
    check(proc->state() == DevHostLifecycleState::Failed);
    check(proc->live_window_count() == 0);
    check(proc->live_native_window_count() == 0);
    check(proc->live_cdp_session_count() == 0);
    check(proc->live_callback_count() == 0);

    proc->shutdown();
    check(proc->state() == DevHostLifecycleState::Exited);
}

} // namespace

int main() {
    test_conservative_capability_matrix();
    test_session_restart_invalidates_old_handles_and_callbacks();
    test_failure_path_tears_down_cleanly();
    std::cout << "kova_macos_dev_host_lifecycle_tests: all checks passed\n";
    return 0;
}
