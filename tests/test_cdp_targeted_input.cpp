#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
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

void test_targeted_input_hittest_occlusion_disabled_scroll_and_gesture_cleanup() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov609_input_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir);

    DevSession session(
        "wt_6090000000000001",
        wt_dir.string(),
        "KovaInputApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6090000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_input_gen1_0001";
    cfg.source_revision = "609abcd";
    cfg.build_identity = "bld_60900000000000016090000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19409;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_input_0123456789";
    cfg.pid = 8901;
    cfg.start_time_ns = 8901000;

    std::string err;
    check(session.launch(cfg, &err), err);

    CdpRouter router(session);
    install_cdp_dom_ax_handlers(router);
    DevReloadBaselineManager reload_mgr(session, router);
    install_cdp_reload_baseline_handlers(router, reload_mgr);
    CdpTargetedInputManager input_mgr(session, router);
    install_cdp_targeted_input_handlers(router, input_mgr);

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string ctrl_sid;
    const uint64_t ctrl_cid = router.connect_page_client(tid, "controller", &ctrl_sid, &err);
    check(ctrl_cid != 0 && !ctrl_sid.empty(), err);

    std::string obs_sid;
    const uint64_t obs_cid = router.connect_page_client(tid, "observer", &obs_sid, &err);
    check(obs_cid != 0 && !obs_sid.empty(), err);

    int next_id = 1;
    auto call = [&](uint64_t cid, const std::string& sid, std::string method,
                    std::string params = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            cid,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. Observer MUST be rejected from dispatching Input.* commands (-32006)!
    const auto obs_click = call(obs_cid, obs_sid, "Input.dispatchMouseEvent",
                                "{\"type\":\"mousePressed\",\"x\":50,\"y\":44,\"button\":\"left\"}");
    check(obs_click.at("error").at("code").number<int>().value_or(0) == -32006);
    check(session.active_process()->app_snapshot(tid).button_clicks == 0);

    // 2. Out-of-viewport coordinate returns -32003 COORDINATE_OUT_OF_CLIP!
    const auto oob = call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
                          "{\"type\":\"mousePressed\",\"x\":900,\"y\":44,\"button\":\"left\"}");
    check(oob.at("error").at("code").number<int>().value_or(0) == -32003);

    // 3. Targeted mouse click on IncrementButton (x=50, y=44 -> inside [0,180)x[28,60))
    //    Also verify inverse 2x DPR coordinate transform (raw x=100, y=88 at deviceScaleFactor=2.0 -> vx=50, vy=44)!
    const auto p1 = call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
                         "{\"type\":\"mousePressed\",\"x\":100,\"y\":88,\"deviceScaleFactor\":2.0,\"button\":\"left\"}");
    check(p1.at("result").is_object());
    check(input_mgr.gesture_state(ctrl_sid).pressed_buttons_mask == 1u);

    const auto r1 = call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
                         "{\"type\":\"mouseReleased\",\"x\":100,\"y\":88,\"deviceScaleFactor\":2.0,\"button\":\"left\"}");
    check(r1.at("result").is_object());
    check(input_mgr.gesture_state(ctrl_sid).pressed_buttons_mask == 0u);
    check(session.active_process()->app_snapshot(tid).button_clicks == 1);

    // Verify four-stage outcome separation: action_delivered == "dispatched", business_outcome == "not_checked"!
    const auto rec1 = call(ctrl_cid, ctrl_sid, "KovaDev.getLastInputReceipt");
    check(rec1.at("result").at("hit_instance_id").text() == "inst_btn_increment");
    check(rec1.at("result").at("outcomes").at("action_delivered").text() == "dispatched");
    check(rec1.at("result").at("outcomes").at("business_outcome").text() == "not_checked");

    // 4. Disabled button MUST reject click with -32006 (action_delivered == "disabled") and NOT increment!
    (void)call(ctrl_cid, ctrl_sid, "KovaDev.dispatch",
               "{\"action\":\"control.set_enabled\",\"payload\":\"button:false\"}");
    const auto dis_p = call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
                            "{\"type\":\"mousePressed\",\"x\":50,\"y\":44,\"button\":\"left\"}");
    check(dis_p.at("error").at("code").number<int>().value_or(0) == -32006);
    check(input_mgr.last_receipt().action_delivered == "disabled");
    check(session.active_process()->app_snapshot(tid).button_clicks == 1);
    (void)call(ctrl_cid, ctrl_sid, "KovaDev.dispatch",
               "{\"action\":\"control.set_enabled\",\"payload\":\"button:true\"}");

    // 5. Modal popup z-order occlusion: open popup -> clicking IncrementButton at (50, 44) hits modal dialog
    //    and returns -32006 (action_delivered == "occluded"), NEVER bypassing hit-test to click button!
    (void)call(ctrl_cid, ctrl_sid, "KovaDev.dispatch",
               "{\"action\":\"popup.open\",\"payload\":\"Confirm?\"}");
    const auto occ_p = call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
                            "{\"type\":\"mousePressed\",\"x\":50,\"y\":44,\"button\":\"left\"}");
    check(occ_p.at("error").at("code").number<int>().value_or(0) == -32006);
    check(input_mgr.last_receipt().action_delivered == "occluded");
    check(input_mgr.last_receipt().hit_role == "dialog");
    check(session.active_process()->app_snapshot(tid).button_clicks == 1);

    // Escape key closes open modal popup cleanly!
    const auto esc = call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
                          "{\"type\":\"keyDown\",\"key\":\"Escape\"}");
    check(esc.at("result").is_object());
    check(!session.active_process()->app_snapshot(tid).popup_open);
    (void)call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
               "{\"type\":\"keyUp\",\"key\":\"Escape\"}");

    // 6. Focus DevTextInput (x=80, y=76 -> inside [0,280)x[60,92)), type via Backspace + insertText + keyDown!
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mousePressed\",\"x\":80,\"y\":76,\"button\":\"left\"}").at("result").is_object());
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mouseReleased\",\"x\":80,\"y\":76,\"button\":\"left\"}").at("result").is_object());
    // "initial" -> Backspace x 7 -> "" -> insertText "kova" -> keyDown "_ui" -> "kova_ui"
    for (int i = 0; i < 7; ++i) {
        (void)call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
                   "{\"type\":\"keyDown\",\"key\":\"Backspace\"}");
        (void)call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
                   "{\"type\":\"keyUp\",\"key\":\"Backspace\"}");
    }
    check(call(ctrl_cid, ctrl_sid, "Input.insertText",
               "{\"text\":\"kova\"}").at("result").is_object());
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
               "{\"type\":\"keyDown\",\"key\":\"_\",\"text\":\"_ui\"}").at("result").is_object());
    (void)call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
               "{\"type\":\"keyUp\",\"key\":\"_\"}");
    check(session.active_process()->app_snapshot(tid).input_text == "kova_ui");

    // 7. Scroll wheel real-time hit-test shift!
    // At scroll_y=0, clicking (60, 102) inside DevScrollList [0,320)x[92,212) hits Row0 (inst_row_key_0).
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mouseMoved\",\"x\":60,\"y\":102}").at("result").is_object());
    check(input_mgr.last_receipt().hit_instance_id == "inst_row_key_0");

    // Dispatch mouseWheel deltaY=56 (2 rows * 28px) -> same viewport coordinate (60, 102) now hits inst_row_key_2!
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mouseWheel\",\"x\":60,\"y\":102,\"deltaX\":0,\"deltaY\":56}").at("result").is_object());
    check(call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mouseMoved\",\"x\":60,\"y\":102}").at("result").is_object());
    check(input_mgr.last_receipt().hit_instance_id == "inst_row_key_2");

    // 8. Automatic gesture state cleanup on disconnect!
    // Leave mousePressed + Shift modifier + key "a" held down, then disconnect controller client!
    (void)call(ctrl_cid, ctrl_sid, "Input.dispatchMouseEvent",
               "{\"type\":\"mousePressed\",\"x\":50,\"y\":44,\"button\":\"left\",\"modifiers\":8}");
    (void)call(ctrl_cid, ctrl_sid, "Input.dispatchKeyEvent",
               "{\"type\":\"keyDown\",\"key\":\"a\",\"modifiers\":8}");
    check(input_mgr.gesture_state(ctrl_sid).pressed_buttons_mask == 1u);
    check(input_mgr.gesture_state(ctrl_sid).active_modifiers == 8u);
    check(input_mgr.gesture_state(ctrl_sid).pressed_keys.size() == 1u);

    (void)router.disconnect_client(ctrl_cid);
    const auto cleaned = input_mgr.gesture_state(ctrl_sid);
    check(cleaned.pressed_buttons_mask == 0u, "disconnect must clear pressed mouse buttons");
    check(cleaned.active_modifiers == 0u, "disconnect must clear active modifiers");
    check(cleaned.pressed_keys.empty(), "disconnect must clear held keys");
    check(cleaned.cleanup_epochs >= 1u);
}

} // namespace

int main() {
    test_targeted_input_hittest_occlusion_disabled_scroll_and_gesture_cleanup();
    std::cout << "kova_cdp_targeted_input_tests: all checks passed\n";
    return 0;
}
