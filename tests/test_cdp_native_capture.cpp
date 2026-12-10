#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/cdp_targeted_input.hpp"

#include <cstdint>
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

void check(bool cond, std::string_view msg = "check failed",
           std::source_location at = std::source_location::current()) {
    if (cond) return;
    std::cerr << at.file_name() << ':' << at.line() << ": " << msg << '\n';
    std::exit(EXIT_FAILURE);
}

std::vector<uint8_t> base64_decode(std::string_view in) {
    static constexpr int8_t kLut[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    };
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
        const int8_t v = kLut[c];
        if (v < 0) continue;
        acc = (acc << 6u) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFFu));
        }
    }
    return out;
}

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24u) |
           (static_cast<uint32_t>(p[1]) << 16u) |
           (static_cast<uint32_t>(p[2]) << 8u) |
           static_cast<uint32_t>(p[3]);
}

void test_native_screenshot_png_identity_clip_and_stale_texture_guard() {
    const auto wt_dir = std::filesystem::temp_directory_path() / "kova_kov610_capture_wt";
    std::filesystem::remove_all(wt_dir);
    std::filesystem::create_directories(wt_dir);

    DevSession session(
        "wt_6100000000000001",
        wt_dir.string(),
        "KovaCaptureApp",
        []() { return create_gtk4_dev_host_adapter(); });

    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_6100000000000001";
    cfg.worktree_root = wt_dir.string();
    cfg.application_run_id = "run_capture_gen1_0001";
    cfg.source_revision = "610beef";
    cfg.build_identity = "bld_61000000000000016100000000000001";
    cfg.profile_dir = (wt_dir / "profile").string();
    cfg.endpoint_host = "127.0.0.1";
    cfg.endpoint_port = 19410;
    cfg.endpoint_bind_verified = true;
    cfg.run_token = "tok_capture_0123456789";
    cfg.pid = 9001;
    cfg.start_time_ns = 9001000;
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

    // 1. Page.getLayoutMetrics & pure standard Page.captureScreenshot response!
    const auto metrics = call("Page.getLayoutMetrics").at("result");
    check(metrics.at("cssLayoutViewport").at("clientWidth").number<int>().value_or(0) == 360);
    check(metrics.at("cssLayoutViewport").at("clientHeight").number<int>().value_or(0) == 260);

    const auto shot1_res = call("Page.captureScreenshot").at("result");
    // Standard CDP response MUST ONLY have "data" (zero non-standard fields)!
    check(shot1_res.at("data").is_string() && !shot1_res.at("frame_id").present());
    const auto png1 = base64_decode(shot1_res.at("data").text());
    check(png1.size() > 64);
    check(png1[0] == 137 && png1[1] == 80 && png1[2] == 78 && png1[3] == 71);
    check(read_be32(png1.data() + 16) == 360u && read_be32(png1.data() + 20) == 260u);

    const auto rec1 = call("KovaDev.getLastCaptureReceipt").at("result");
    check(rec1.at("application_run_id").text() == "run_capture_gen1_0001");
    check(rec1.at("target_id").text() == tid);
    check(rec1.at("content_sha256").text().size() == 64u);
    check(rec1.at("missing_system_effects").is_array());
    const uint64_t fid1 = rec1.at("frame_id").number<uint64_t>().value_or(0);
    const std::string sha1 = rec1.at("content_sha256").text();
    check(fid1 >= 1u);

    // 2. Repeated capture with ZERO state/code change MUST NOT bump frame_id and reports 0x0 damage!
    (void)call("Page.captureScreenshot");
    const auto rec1_repeat = call("KovaDev.getLastCaptureReceipt").at("result");
    check(rec1_repeat.at("frame_id").number<uint64_t>().value_or(0) == fid1);
    check(rec1_repeat.at("content_sha256").text() == sha1);
    check(rec1_repeat.at("damage_rect").at("width").number<int>().value_or(-1) == 0);

    // 3. Mutate UI state via Input.dispatchMouseEvent click on IncrementButton -> pixels & SHA-256 MUST change,
    //    frame_id MUST advance monotonically, and damage_rect MUST be strictly smaller than full 360x260 window!
    (void)call("Input.dispatchMouseEvent",
               "{\"type\":\"mousePressed\",\"x\":50,\"y\":44,\"button\":\"left\"}");
    (void)call("Input.dispatchMouseEvent",
               "{\"type\":\"mouseReleased\",\"x\":50,\"y\":44,\"button\":\"left\"}");
    const auto shot2_res = call("Page.captureScreenshot").at("result");
    const auto rec2 = call("KovaDev.getLastCaptureReceipt").at("result");
    check(rec2.at("frame_id").number<uint64_t>().value_or(0) > fid1);
    check(rec2.at("content_sha256").text() != sha1, "click mutation must change rendered PNG pixels");
    const int dmg_w = rec2.at("damage_rect").at("width").number<int>().value_or(0);
    const int dmg_h = rec2.at("damage_rect").at("height").number<int>().value_or(0);
    check(dmg_w > 0 && dmg_w <= 180 && dmg_h > 0 && dmg_h <= 34,
          "button click damage rect must localize to IncrementButton bounds");

    // 4. Clip & scale (100x50 at scale 2.0 -> 200x100 PNG) + out-of-clip (-32003)!
    const auto clipped = call(
        "Page.captureScreenshot",
        "{\"clip\":{\"x\":10,\"y\":20,\"width\":100,\"height\":50,\"scale\":2.0}}");
    const auto png_clip = base64_decode(clipped.at("result").at("data").text());
    check(read_be32(png_clip.data() + 16) == 200u && read_be32(png_clip.data() + 20) == 100u);

    const auto oob_clip = call(
        "Page.captureScreenshot",
        "{\"clip\":{\"x\":500,\"y\":500,\"width\":40,\"height\":40,\"scale\":1.0}}");
    check(oob_clip.at("error").at("code").number<int>().value_or(0) == -32003);

    // 5. Stale-texture guard & backend failure (-32004, never silent placeholder) & cancellation (-32007)!
    const auto cancelled = call("Page.captureScreenshot", "{\"cancelRequested\":true}");
    check(cancelled.at("error").at("code").number<int>().value_or(0) == -32007);

    (void)call("KovaDev.setCaptureFaultInjection", "{\"staleTextureReuse\":true}");
    (void)call("KovaDev.dispatch", "{\"action\":\"button.click\"}");
    const auto stale_err = call("Page.captureScreenshot");
    check(stale_err.at("error").at("code").number<int>().value_or(0) == -32004);

    (void)call("KovaDev.setCaptureFaultInjection",
               "{\"failBackend\":true,\"staleTextureReuse\":false}");
    const auto fail_err = call("Page.captureScreenshot");
    check(fail_err.at("error").at("code").number<int>().value_or(0) == -32004);

    // Verify Page.reload still chains cleanly alongside Page.captureScreenshot!
    (void)call("KovaDev.setCaptureFaultInjection",
               "{\"failBackend\":false,\"staleTextureReuse\":false}");
    check(call("Page.reload").at("result").is_object());
}

} // namespace

int main() {
    test_native_screenshot_png_identity_clip_and_stale_texture_guard();
    std::cout << "kova_cdp_native_capture_tests: all checks passed\n";
    return 0;
}
