#include "kova/common/json.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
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

void test_gtk4_dev_host_minimal_app_and_lifecycle() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "kova_kov606_gtk4_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const auto res_file = tmp_dir / "worktree_resource.txt";
    {
        std::ofstream out(res_file);
        out << "Linux GTK4 Worktree Alpha Resource v1\n";
    }

    DevSession session(
        "wt_aaaa222233334444",
        tmp_dir.string(),
        "KovaGtk4DevApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.application_run_id = "run_gtk4_gen1_0001";
    cfg.source_revision = "7f9ce94";
    cfg.build_identity = "bld_aaaa2222333344445555666677778888";
    cfg.resource_path = res_file.string();
    cfg.profile_dir = (tmp_dir / "profile_g1").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19201;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_gtk4_0123456789";
    cfg.pid = 2001;
    cfg.start_time_ns = 2000001;

    std::string err;
    check(session.launch(cfg, &err), err);

    auto* proc = session.active_process();
    check(proc != nullptr && proc->state() == DevHostLifecycleState::Ready);
    check(proc->capabilities().backend == "gtk4");
    check(proc->capabilities().graphics_session_dependency ==
          GraphicsSessionDependency::DisplayServerRequired);
    check(!proc->capabilities().full_browser_compatible);
    check(proc->capabilities().query_capability("background_non_intrusive_capture") ==
          CapabilityStatus::Unsupported);
    check(proc->capabilities().query_capability("background_non_intrusive_input") ==
          CapabilityStatus::Unsupported);
    check(proc->capabilities().query_capability("no_window_server_hidden_window") ==
          CapabilityStatus::Unsupported);
    check(proc->capabilities().query_capability("native_accessibility_tree") ==
          CapabilityStatus::Supported);

    const std::string main_id = proc->live_windows().front().target_id;
    auto snap = proc->app_snapshot(main_id);
    check(snap.loaded_resource_label == "Linux GTK4 Worktree Alpha Resource v1");
    check(snap.scroll_items.size() == 6);

    auto dispatch = [&](std::string method, std::string payload = "") {
        return session.dispatch(HostMessageEnvelope{
            .application_run_id = cfg.application_run_id,
            .target_id = main_id,
            .process_generation = 1,
            .method = std::move(method),
            .payload = std::move(payload),
        });
    };

    // Unverified background non-intrusive capture/input must be explicitly rejected (-32001).
    const auto bg_cap = dispatch("background.capture");
    check(!bg_cap.ok && bg_cap.cdp_error_code == -32001);
    const auto bg_in = dispatch("background.input");
    check(!bg_in.ok && bg_in.cdp_error_code == -32001);

    // Exercise GTK4 retained host controls: button click, text input, scroll list, popup overlay.
    check(dispatch("button.click").ok);
    const auto input_res = dispatch("input.set_text", "Hello GTK4");
    check(input_res.ok && input_res.message == "text=Hello GTK4");
    check(dispatch("scroll.set_y", "64").ok);
    check(dispatch("popup.open", "Confirm Linux Dev Action").ok);

    snap = proc->app_snapshot(main_id);
    check(snap.button_clicks == 1);
    check(snap.input_text == "Hello GTK4");
    check(snap.scroll_y == 64.0f);
    check(snap.popup_open);

    // Verify GTK4 accessibility tree projection is valid JSON and reflects mounted controls.
    const auto ax_res = dispatch("accessibility.tree");
    check(ax_res.ok);
    const auto ax_json = JsonReader(ax_res.message).read();
    check(ax_json.at("name").text() == "DevHostRoot");
    check(ax_res.message.find("ResourceHeader") != std::string::npos);
    check(ax_res.message.find("IncrementButton") != std::string::npos);
    check(ax_res.message.find("IncrementLabel") != std::string::npos);
    check(ax_res.message.find("DevTextInput") != std::string::npos);
    check(ax_res.message.find("DevScrollList") != std::string::npos);
    check(ax_res.message.find("DevPopupOverlay") != std::string::npos);

    check(dispatch("popup.close").ok);
    check(!proc->app_snapshot(main_id).popup_open);

    // Multi-window lifecycle: open secondary popup window & verify close cleanup.
    int cb_hits = 0;
    auto secondary = proc->open_window("Secondary GTK4 Popup", WindowKind::NativePopup);
    check(secondary.has_value());
    (void)proc->register_window_callback(secondary->target_id, [&](std::string_view) { ++cb_hits; });
    check(proc->live_window_count() == 2 && proc->live_native_window_count() == 2);
    check(proc->live_callback_count() == 1);
    check(session.dispatch(HostMessageEnvelope{
        .application_run_id = cfg.application_run_id,
        .target_id = secondary->target_id,
        .process_generation = 1,
        .method = "button.click",
    }).ok);
    check(cb_hits == 1);
    check(proc->close_window(secondary->target_id));
    check(proc->live_window_count() == 1 && proc->live_native_window_count() == 1);
    check(proc->live_callback_count() == 0);

    // Restart invalidates old window/run handles cleanly with zero orphans.
    cfg.application_run_id = "run_gtk4_gen2_0002";
    cfg.profile_dir = (tmp_dir / "profile_g2").string();
    check(session.restart(cfg, &err), err);

    const auto stale = session.dispatch(HostMessageEnvelope{
        .application_run_id = "run_gtk4_gen1_0001",
        .target_id = main_id,
        .process_generation = 1,
        .method = "button.click",
    });
    check(!stale.ok && stale.cdp_error_code == -32002);

    // Verify emitted manifest conforms to kova.ui.dev_session_manifest.v1 fields.
    const auto manifest_json = JsonReader(session.active_process()->manifest_json()).read();
    check(manifest_json.at("host").at("backend").text() == "gtk4");
    check(manifest_json.at("host").at("graphics_session_dependency").text() ==
          "display_server_required");
    check(manifest_json.at("identity").at("application_run_id").text() == "run_gtk4_gen2_0002");

    session.shutdown();
    check(session.active_process() == nullptr);
    std::filesystem::remove_all(tmp_dir);
}

} // namespace

int main() {
    test_gtk4_dev_host_minimal_app_and_lifecycle();
    std::cout << "kova_gtk4_dev_host_tests: all checks passed\n";
    return 0;
}
