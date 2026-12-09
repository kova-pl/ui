#include "kova/common/json.hpp"
#include "kova/dev/cdp_router.hpp"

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

DevHostLaunchConfig make_cfg(std::string wt_id, std::string run_id, uint16_t port) {
    DevHostLaunchConfig cfg;
    cfg.worktree_id = std::move(wt_id);
    cfg.worktree_root = "/tmp/" + cfg.worktree_id;
    cfg.app_name = "KovaCdpRouterApp";
    cfg.application_run_id = std::move(run_id);
    cfg.source_revision = "b64dde1";
    cfg.build_identity = "bld_1234567890abcdef1234567890abcdef";
    cfg.profile_dir = "/tmp/prof_" + cfg.application_run_id;
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = port;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_router_0123456789";
    cfg.pid = 7777;
    cfg.start_time_ns = 7777000;
    return cfg;
}

void test_rfc6455_websocket_handshake_and_framing() {
    // Official RFC 6455 Section 4.2.2 test vector.
    check(compute_websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") ==
          "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    // Small masked client frame + extended 16-bit masked client frame.
    const std::string small = "{\"id\":1,\"method\":\"Target.getTargets\"}";
    const std::string wire_small = encode_websocket_frame(0x1u, small, true, 0xCAFEBABEu);
    const auto dec_small = decode_websocket_frame(wire_small, true);
    check(dec_small.status == WsFrameStatus::Ok);
    check(dec_small.fin && dec_small.opcode == 0x1u);
    check(dec_small.payload == small);
    check(dec_small.consumed_bytes == wire_small.size());

    // Unmasked client->server frame MUST be rejected with ProtocolError per RFC 6455.
    const std::string unmasked = encode_websocket_frame(0x1u, small, false);
    const auto dec_unmasked = decode_websocket_frame(unmasked, true);
    check(dec_unmasked.status == WsFrameStatus::ProtocolError);

    // 16-bit extended payload (> 125 bytes).
    const std::string medium(600, 'K');
    const std::string wire_med = encode_websocket_frame(0x1u, medium, true, 0x11223344u);
    const auto dec_med = decode_websocket_frame(wire_med, true);
    check(dec_med.status == WsFrameStatus::Ok && dec_med.payload == medium);
}

void test_multi_observer_controller_ownership_and_restart_invalidation() {
    DevSession session(
        "wt_1111111111111111",
        "/tmp/wt_1111111111111111",
        "KovaCdpRouterApp",
        []() { return create_gtk4_dev_host_adapter(); });
    check(session.launch(make_cfg("wt_1111111111111111", "run_cdp_gen1_0001", 19301)));

    CdpRouter router(session);

    // Honest product identity in /json/version (no Chrome spoofing).
    const auto ver = JsonReader(router.http_json_version()).read();
    check(ver.at("Browser").text().starts_with("KovaUI/"));
    check(ver.at("Browser").text().find("Chrome") == std::string::npos);

    // Reject mismatched run_id on browser WebSocket connect.
    std::string cerr;
    check(router.connect_browser_client("run_wrong_instance", &cerr) == 0);

    const uint64_t ctrl_client = router.connect_browser_client("run_cdp_gen1_0001", &cerr);
    const uint64_t obs_client = router.connect_browser_client("run_cdp_gen1_0001", &cerr);
    check(ctrl_client != 0 && obs_client != 0);

    // Enable discovery on both clients -> both receive initial Target.targetCreated.
    const auto d1 = router.handle_message(
        ctrl_client, "{\"id\":1,\"method\":\"Target.setDiscoverTargets\",\"params\":{\"discover\":true}}");
    const auto d2 = router.handle_message(
        obs_client, "{\"id\":1,\"method\":\"Target.setDiscoverTargets\",\"params\":{\"discover\":true}}");
    check(d1.events.size() == 1 && d2.events.size() == 1);

    const auto main_tid = JsonReader(d1.events[0].json_payload)
                              .read()
                              .at("params")
                              .at("targetInfo")
                              .at("targetId")
                              .text();
    check(!main_tid.empty());

    // First attach becomes controller; second default attach becomes observer; explicit second controller fails!
    const auto att_ctrl = router.handle_message(
        ctrl_client,
        "{\"id\":2,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid + "\"}}");
    const std::string ctrl_sid =
        JsonReader(att_ctrl.reply).read().at("result").at("sessionId").text();
    check(!ctrl_sid.empty() && ctrl_sid != "run_cdp_gen1_0001");
    check(router.controller_session_for_target(main_tid) == ctrl_sid);

    const auto dup_ctrl = router.handle_message(
        obs_client,
        "{\"id\":3,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid +
            "\",\"role\":\"controller\"}}");
    check(JsonReader(dup_ctrl.reply).read().at("error").at("code").number<int>() == -32001);

    const auto att_obs = router.handle_message(
        obs_client,
        "{\"id\":4,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid +
            "\",\"role\":\"observer\"}}");
    const std::string obs_sid =
        JsonReader(att_obs.reply).read().at("result").at("sessionId").text();
    check(!obs_sid.empty() && obs_sid != ctrl_sid);

    // Observer cannot execute mutating actions (-32001), but controller can!
    const auto obs_mut = router.handle_message(
        obs_client,
        "{\"id\":5,\"sessionId\":\"" + obs_sid +
            "\",\"method\":\"KovaDev.dispatch\",\"params\":{\"action\":\"button.click\"}}");
    check(JsonReader(obs_mut.reply).read().at("error").at("code").number<int>() == -32001);

    const auto ctrl_mut = router.handle_message(
        ctrl_client,
        "{\"id\":6,\"sessionId\":\"" + ctrl_sid +
            "\",\"method\":\"KovaDev.dispatch\",\"params\":{\"action\":\"button.click\"}}");
    check(JsonReader(ctrl_mut.reply).read().at("result").at("actionSequence").number<int>() == 1);

    // Unknown / browser-only methods MUST return -32601 (never empty {} success).
    const auto eval_res = router.handle_message(
        ctrl_client,
        "{\"id\":7,\"sessionId\":\"" + ctrl_sid +
            "\",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"1+1\"}}");
    check(JsonReader(eval_res.reply).read().at("error").at("code").number<int>() == -32601);

    // Create secondary window -> both discovering clients receive Target.targetCreated; repeated close -> -32002.
    const auto create_win = router.handle_message(
        ctrl_client,
        "{\"id\":8,\"method\":\"Target.createTarget\",\"params\":{\"title\":\"Popup2\",\"type\":\"native_popup\"}}");
    const std::string popup_tid =
        JsonReader(create_win.reply).read().at("result").at("targetId").text();
    check(!popup_tid.empty() && create_win.events.size() == 2);

    const auto close_ok = router.handle_message(
        ctrl_client,
        "{\"id\":9,\"method\":\"Target.closeTarget\",\"params\":{\"targetId\":\"" + popup_tid + "\"}}");
    check(JsonReader(close_ok.reply).read().at("result").at("success").flag());

    const auto close_dup = router.handle_message(
        ctrl_client,
        "{\"id\":10,\"method\":\"Target.closeTarget\",\"params\":{\"targetId\":\"" + popup_tid + "\"}}");
    check(JsonReader(close_dup.reply).read().at("error").at("code").number<int>() == -32002);

    // Disconnect controller client -> releases controller lock so observer client can attach as controller!
    (void)router.disconnect_client(ctrl_client);
    check(router.controller_session_for_target(main_tid).empty());

    const auto promote = router.handle_message(
        obs_client,
        "{\"id\":11,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid +
            "\",\"role\":\"controller\"}}");
    const std::string new_ctrl_sid =
        JsonReader(promote.reply).read().at("result").at("sessionId").text();
    check(!new_ctrl_sid.empty() && router.controller_session_for_target(main_tid) == new_ctrl_sid);

    // Restart process -> invalidates all old sessions and targets (-32002) and emits detached/destroyed/created events.
    std::vector<CdpOutboundEvent> restart_events;
    check(router.restart_process(make_cfg("wt_1111111111111111", "run_cdp_gen2_0002", 19301),
                                 &restart_events));
    check(!restart_events.empty());

    const auto stale_cmd = router.handle_message(
        obs_client,
        "{\"id\":12,\"sessionId\":\"" + new_ctrl_sid +
            "\",\"method\":\"KovaDev.dispatch\",\"params\":{\"action\":\"button.click\"}}");
    check(JsonReader(stale_cmd.reply).read().at("error").at("code").number<int>() == -32002);

    const auto stale_attach = router.handle_message(
        obs_client,
        "{\"id\":13,\"method\":\"Target.attachToTarget\",\"params\":{\"targetId\":\"" + main_tid + "\"}}");
    check(JsonReader(stale_attach.reply).read().at("error").at("code").number<int>() == -32002);

    (void)router.shutdown_session();
}

} // namespace

int main() {
    test_rfc6455_websocket_handshake_and_framing();
    test_multi_observer_controller_ownership_and_restart_invalidation();
    std::cout << "kova_cdp_target_routing_tests: all checks passed\n";
    return 0;
}
