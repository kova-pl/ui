#include "kova/common/json.hpp"
#include "kova/dev/macos_dev_host.hpp"

#import <Cocoa/Cocoa.h>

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

void test_macos_appkit_dev_host_minimal_app_and_lifecycle() {
    const auto tmp_dir = std::filesystem::temp_directory_path() / "kova_kov606_appkit_test";
    std::filesystem::create_directories(tmp_dir);
    const auto res_file = tmp_dir / "worktree_resource.txt";
    {
        std::ofstream out(res_file);
        out << "MacOS Worktree Alpha Resource v1\n";
    }

    DevSession session(
        "wt_1111222233334444",
        tmp_dir.string(),
        "KovaMacDevApp",
        []() { return create_macos_appkit_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.application_run_id = "run_macos_gen1_0001";
    cfg.source_revision = "7f9ce94";
    cfg.build_identity = "bld_11112222333344445555666677778888";
    cfg.resource_path = res_file.string();
    cfg.profile_dir = (tmp_dir / "profile_g1").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19101;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_macos_0123456789";
    cfg.pid = 1001;
    cfg.start_time_ns = 1000001;

    std::string err;
    check(session.launch(cfg, &err), err);

    auto* proc = session.active_process();
    check(proc != nullptr && proc->state() == DevHostLifecycleState::Ready);
    check(proc->capabilities().backend == "macos_appkit");
    check(proc->capabilities().graphics_session_dependency ==
          GraphicsSessionDependency::WindowServerRequired);
    check(!proc->capabilities().full_browser_compatible);
    check(proc->capabilities().query_capability("background_non_intrusive_capture") ==
          CapabilityStatus::Unsupported);
    check(proc->capabilities().query_capability("background_non_intrusive_input") ==
          CapabilityStatus::Unsupported);
    check(proc->capabilities().query_capability("no_window_server_hidden_window") ==
          CapabilityStatus::Unsupported);

    const std::string main_id = proc->live_windows().front().target_id;
    auto snap = proc->app_snapshot(main_id);
    check(snap.loaded_resource_label == "MacOS Worktree Alpha Resource v1");
    check(snap.scroll_items.size() == 6);

    // Exercise real AppKit controls: button click, text input, scroll list, popup panel.
    auto dispatch = [&](std::string method, std::string payload = "") {
        return session.dispatch(HostMessageEnvelope{
            .application_run_id = cfg.application_run_id,
            .target_id = main_id,
            .process_generation = 1,
            .method = std::move(method),
            .payload = std::move(payload),
        });
    };

    check(dispatch("button.click").ok);
    check(dispatch("input.set_text", "Hello AppKit").ok);
    check(dispatch("scroll.set_y", "48").ok);
    check(dispatch("popup.open", "Confirm Dev Action").ok);

    snap = proc->app_snapshot(main_id);
    check(snap.button_clicks == 1);
    check(snap.input_text == "Hello AppKit");
    check(snap.scroll_y == 48.0f);
    check(snap.popup_open);
    const auto ax_res = dispatch("accessibility.tree");
    check(ax_res.ok && ax_res.message.find("DevHostRoot") != std::string::npos);
    check(dispatch("popup.close").ok);
    check(!proc->app_snapshot(main_id).popup_open);

    // Multi-window lifecycle: open secondary popup window & verify close cleanup.
    auto secondary = proc->open_window("Secondary Popup", WindowKind::NativePopup);
    check(secondary.has_value());
    check(proc->live_window_count() == 2 && proc->live_native_window_count() == 2);
    check(proc->close_window(secondary->target_id));
    check(proc->live_window_count() == 1 && proc->live_native_window_count() == 1);

    // Restart invalidates old window/run handles cleanly with zero orphans.
    cfg.application_run_id = "run_macos_gen2_0002";
    cfg.profile_dir = (tmp_dir / "profile_g2").string();
    check(session.restart(cfg, &err), err);

    const auto stale = session.dispatch(HostMessageEnvelope{
        .application_run_id = "run_macos_gen1_0001",
        .target_id = main_id,
        .process_generation = 1,
        .method = "button.click",
    });
    check(!stale.ok && stale.cdp_error_code == -32002);

    // Verify emitted manifest conforms to kova.ui.dev_session_manifest.v1 fields.
    const auto manifest_json = JsonReader(session.active_process()->manifest_json()).read();
    check(manifest_json.at("host").at("backend").text() == "macos_appkit");
    check(manifest_json.at("host").at("graphics_session_dependency").text() ==
          "window_server_required");

    session.shutdown();
    check(session.active_process() == nullptr);
    std::filesystem::remove_all(tmp_dir);
}

} // namespace

int main() {
    @autoreleasepool {
        test_macos_appkit_dev_host_minimal_app_and_lifecycle();
    }
    std::cout << "kova_macos_dev_host_appkit_tests: all checks passed\n";
    return 0;
}
