#include "kova/common/json.hpp"
#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_incremental_refresh.hpp"
#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdlib>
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

DevHostLaunchConfig make_cfg() {
    DevHostLaunchConfig cfg;
    cfg.worktree_id = "wt_f5_incremental_refresh_0001";
    cfg.worktree_root = "/tmp/kova_wt_f5_refresh";
    cfg.app_name = "KovaIncrementalApp";
    cfg.application_run_id = "run_f5_0001";
    cfg.source_revision = "rev_f5_base";
    cfg.build_identity = "bld_f5_base_0001";
    cfg.run_token = "tok_f5_0001";
    cfg.window_width = 520;
    cfg.window_height = 360;
    return cfg;
}

} // namespace

int main() {
    DevSession session(
        "wt_f5_incremental_refresh_0001",
        "/tmp/kova_wt_f5_refresh",
        "KovaIncrementalApp",
        []() { return create_gtk4_dev_host_adapter(); });
    std::string err;
    check(session.launch(make_cfg(), &err), "launch failed");

    CdpRouter router(session);
    install_cdp_dom_ax_handlers(router);
    CdpNativeCaptureManager capture_mgr(session);
    install_cdp_native_capture_handlers(router, capture_mgr);
    CdpObservationBarrierManager barrier_mgr(session, capture_mgr, 16);
    install_cdp_observation_barrier_handlers(router, barrier_mgr);
    CdpIncrementalRefreshRouter refresh_mgr(session, capture_mgr, barrier_mgr,
                                            /*allow_verified_function_patch=*/false);
    install_cdp_incremental_refresh_handlers(
        router, refresh_mgr, []() { return create_gtk4_dev_host_adapter(); });

    const std::string tid = session.active_process()->live_windows().front().target_id;
    std::string sid;
    const uint64_t ctl = router.connect_page_client(tid, "controller", &sid, &err);
    check(ctl != 0, "connect_page_client failed");

    int next_id = 1;
    auto call = [&](std::string method, std::string params = "{}") -> Json {
        const int id = next_id++;
        const auto batch = router.handle_message(
            ctl,
            "{\"id\":" + std::to_string(id) + ",\"sessionId\":\"" + sid +
                "\",\"method\":\"" + method + "\",\"params\":" + params + "}");
        return JsonReader(batch.reply).read();
    };

    // 1. Honest policy declaration & unverified function-patch guard (UIR-05 / UIR-10 ADR)
    const Json pol_resp = call("KovaDev.getIncrementalRefreshPolicy");
    check(!pol_resp.at("result").at("verifiedFunctionPatchEnabled").flag());
    check(!pol_resp.at("result").at("claimsSubMsCompileToFrame").flag());

    // 2. User edits input text, selects substring [2, 8], starts CJK IME preedit ("zhongwen", [5, 8]),
    //    scrolls list to y=72, and clicks button twice!
    {
        HostMessageEnvelope click_env;
        click_env.application_run_id = "run_f5_0001";
        click_env.target_id = tid;
        click_env.cdp_session_id = sid;
        click_env.process_generation = session.active_process()->process_generation();
        click_env.method = "button.click";
        check(session.dispatch(click_env).ok);
        check(session.dispatch(click_env).ok);
    }
    const Json seed_resp = call(
        "KovaDev.setControlTransientState",
        "{\"stableKey\":\"inst_input_primary\",\"textValue\":\"draft_filter_42\","
        "\"selectionStart\":2,\"selectionEnd\":8}");
    check(seed_resp.at("result").at("ok").flag());

    const Json ime_seed = call(
        "KovaDev.setControlImePreedit",
        "{\"stableKey\":\"inst_input_primary\",\"composing\":true,"
        "\"preeditText\":\"zhongwen\",\"caretStart\":5,\"caretEnd\":8}");
    check(ime_seed.at("result").at("ok").flag());

    const Json scroll_resp = call(
        "KovaDev.setControlTransientState",
        "{\"stableKey\":\"inst_scroll_0\",\"scrollY\":72.0}");
    check(scroll_resp.at("result").at("ok").flag());

    // 3. Structural sibling prepend at child_index=0 + line shift +15 + unverified SameAbiFunctionPatch request!
    // Must preserve GPU device/atlas generation (0 recreations) AND migrate active CJK IME preedit (KOV-978)!
    const Json r_struct = call(
        "KovaDev.applyIncrementalRefresh",
        "{\"sourceRevision\":\"rev_f5_v2\",\"buildIdentity\":\"bld_f5_v2\","
        "\"editCategory\":\"structure_sibling\","
        "\"requestedLoader\":\"same_abi_function_patch\","
        "\"prependedBannerText\":\"LIVE DEV BANNER\","
        "\"controls\":["
        "{\"stableKey\":\"inst_banner_0\",\"widgetType\":\"Banner\",\"schemaVersion\":1,"
        "\"childIndex\":0,\"sourceLine\":12,\"labelOrInitialText\":\"LIVE DEV BANNER\",\"width\":480},"
        "{\"stableKey\":\"inst_header_0\",\"widgetType\":\"Header\",\"schemaVersion\":1,"
        "\"childIndex\":1,\"sourceLine\":29,\"labelOrInitialText\":\"Updated Header Copy\",\"width\":488},"
        "{\"stableKey\":\"inst_btn_increment\",\"widgetType\":\"Button\",\"schemaVersion\":1,"
        "\"childIndex\":2,\"sourceLine\":33,\"labelOrInitialText\":\"Clicks: 2\",\"width\":240,"
        "\"derivedKey\":\"button_summary\",\"derivedFnFingerprint\":1,\"derivedPrefix\":\"Clicks: \"},"
        "{\"stableKey\":\"inst_input_primary\",\"widgetType\":\"Input\",\"schemaVersion\":1,"
        "\"childIndex\":3,\"sourceLine\":38,\"labelOrInitialText\":\"initial\",\"width\":280},"
        "{\"stableKey\":\"inst_scroll_0\",\"widgetType\":\"Scroll\",\"schemaVersion\":1,"
        "\"childIndex\":4,\"sourceLine\":42,\"width\":320}"
        "]}");
    const Json res_struct = r_struct.at("result");
    check(res_struct.at("ok").flag());
    check(res_struct.at("actualStrategy").text() == "keyed_incremental_patch");
    check(res_struct.at("actualLoader").text() == "conservative_module_reload");
    check(res_struct.at("blockedUnverifiedFunctionPatch").flag());
    check(!res_struct.at("stateReset").flag());
    check(res_struct.at("gpuDeviceRecreationCount").number<int64_t>().value_or(-1) == 0);
    check(res_struct.at("sharedGpuDeviceGeneration").number<int64_t>().value_or(0) == 1);
    check(res_struct.at("glyphAtlasGeneration").number<int64_t>().value_or(0) == 1);
    check(res_struct.at("imePreeditPreserved").flag());
    check(!res_struct.at("imePreeditCanceledOnIncompatibility").flag());
    check(res_struct.at("barrier").at("status").text() == "ready");
    check(res_struct.at("barrier").at("buildIdentity").text() == "bld_f5_v2");

    bool checked_input = false;
    bool checked_scroll = false;
    for (const Json item : res_struct.at("controls").items()) {
        if (item.at("stableKey").text() == "inst_input_primary") {
            check(item.at("textValue").text() == "draft_filter_42");
            check(item.at("selectionStart").number<int64_t>().value_or(-1) == 2);
            check(item.at("selectionEnd").number<int64_t>().value_or(-1) == 8);
            check(item.at("imeComposing").flag());
            check(item.at("imePreeditText").text() == "zhongwen");
            check(item.at("imeCaretStart").number<int64_t>().value_or(-1) == 5);
            check(item.at("imeCaretEnd").number<int64_t>().value_or(-1) == 8);
            checked_input = true;
        }
        if (item.at("stableKey").text() == "inst_scroll_0") {
            check(item.at("scrollY").number<double>().value_or(0.0) == 72.0);
            checked_scroll = true;
        }
    }
    check(checked_input && checked_scroll);

    // Commit/clear active IME composition before testing idle control schema slot bump in step 6
    check(call("KovaDev.setControlImePreedit",
               "{\"stableKey\":\"inst_input_primary\",\"composing\":false}")
              .at("result")
              .at("ok")
              .flag());

    // 4. Callback / derived function edit: MUST invalidate derived cache and trigger UI recomputation!
    const Json r_cb = call(
        "KovaDev.applyIncrementalRefresh",
        "{\"sourceRevision\":\"rev_f5_v3\",\"buildIdentity\":\"bld_f5_v3\","
        "\"editCategory\":\"callback_or_derived\","
        "\"prependedBannerText\":\"LIVE DEV BANNER\","
        "\"controls\":["
        "{\"stableKey\":\"inst_banner_0\",\"widgetType\":\"Banner\",\"schemaVersion\":1,"
        "\"childIndex\":0,\"sourceLine\":12,\"labelOrInitialText\":\"LIVE DEV BANNER\",\"width\":480},"
        "{\"stableKey\":\"inst_header_0\",\"widgetType\":\"Header\",\"schemaVersion\":1,"
        "\"childIndex\":1,\"sourceLine\":29,\"labelOrInitialText\":\"Updated Header Copy\",\"width\":488},"
        "{\"stableKey\":\"inst_btn_increment\",\"widgetType\":\"Button\",\"schemaVersion\":1,"
        "\"childIndex\":2,\"sourceLine\":33,\"labelOrInitialText\":\"Clicks\",\"width\":240,"
        "\"derivedKey\":\"button_summary\",\"derivedFnFingerprint\":2,\"derivedPrefix\":\"TotalHits=\"},"
        "{\"stableKey\":\"inst_input_primary\",\"widgetType\":\"Input\",\"schemaVersion\":1,"
        "\"childIndex\":3,\"sourceLine\":38,\"labelOrInitialText\":\"initial\",\"width\":280},"
        "{\"stableKey\":\"inst_scroll_0\",\"widgetType\":\"Scroll\",\"schemaVersion\":1,"
        "\"childIndex\":4,\"sourceLine\":42,\"width\":320}"
        "]}");
    const Json res_cb = r_cb.at("result");
    check(res_cb.at("actualStrategy").text() == "keyed_incremental_patch");
    check(!res_cb.at("stateReset").flag());
    check(res_cb.at("recomputedDerivedCount").number<int64_t>().value_or(0) == 1);
    const auto inv_keys = res_cb.at("invalidatedDerivedKeys").items();
    check(inv_keys.size() == 1 && inv_keys[0].text() == "button_summary");

    const auto live_app_v3 = session.active_process()->app_snapshot(tid);
    check(live_app_v3.button_label_override == "TotalHits=2 [draft_filter_42]");
    check(live_app_v3.input_text == "draft_filter_42");
    check(live_app_v3.selection_start == 2 && live_app_v3.selection_end == 8);
    check(live_app_v3.scroll_y == 72.0f);

    // 5. Independent clean cold-start parity verification
    const Json r_parity = call("KovaDev.verifyCleanStartParity");
    const Json parity = r_parity.at("result");
    check(parity.at("ok").flag(), parity.at("mismatchDetail").text());
    check(parity.at("rgbaMatch").flag());
    check(parity.at("semanticMatch").flag());
    check(parity.at("incrementalRgbaSha256").text().size() == 64);
    check(parity.at("incrementalRgbaSha256").text() == parity.at("coldStartRgbaSha256").text());

    // 6. Changing idle control schema_version at the SAME childIndex & sourceLine MUST NOT reuse stale input slot!
    const Json r_slot = call(
        "KovaDev.applyIncrementalRefresh",
        "{\"sourceRevision\":\"rev_f5_v4\",\"buildIdentity\":\"bld_f5_v4\","
        "\"editCategory\":\"structure_sibling\","
        "\"prependedBannerText\":\"LIVE DEV BANNER\","
        "\"controls\":["
        "{\"stableKey\":\"inst_banner_0\",\"widgetType\":\"Banner\",\"schemaVersion\":1,"
        "\"childIndex\":0,\"sourceLine\":12,\"labelOrInitialText\":\"LIVE DEV BANNER\",\"width\":480},"
        "{\"stableKey\":\"inst_header_0\",\"widgetType\":\"Header\",\"schemaVersion\":1,"
        "\"childIndex\":1,\"sourceLine\":29,\"labelOrInitialText\":\"Updated Header Copy\",\"width\":488},"
        "{\"stableKey\":\"inst_btn_increment\",\"widgetType\":\"Button\",\"schemaVersion\":1,"
        "\"childIndex\":2,\"sourceLine\":33,\"labelOrInitialText\":\"Clicks\",\"width\":240,"
        "\"derivedKey\":\"button_summary\",\"derivedFnFingerprint\":2,\"derivedPrefix\":\"TotalHits=\"},"
        "{\"stableKey\":\"inst_input_primary\",\"widgetType\":\"Input\",\"schemaVersion\":2,"
        "\"childIndex\":3,\"sourceLine\":38,\"labelOrInitialText\":\"v2_schema_default\",\"width\":280},"
        "{\"stableKey\":\"inst_scroll_0\",\"widgetType\":\"Scroll\",\"schemaVersion\":1,"
        "\"childIndex\":4,\"sourceLine\":42,\"width\":320}"
        "]}");
    const Json res_slot = r_slot.at("result");
    const auto rem_keys = res_slot.at("remountedKeys").items();
    check(rem_keys.size() == 1 && rem_keys[0].text() == "inst_input_primary");
    check(session.active_process()->app_snapshot(tid).input_text == "v2_schema_default");
    check(session.active_process()->app_snapshot(tid).scroll_y == 72.0f);

    // 7. KOV-978: Incompatible signature change ON AN ACTIVELY COMPOSING IME CONTROL
    //    MUST cancel active IME, degrade to CleanResetRebuild, preserve shared GPU device/atlas,
    //    and hold retired GPU buffers behind retireRequiredGpuFence until GPU fence completes!
    check(call("KovaDev.setControlImePreedit",
               "{\"stableKey\":\"inst_input_primary\",\"composing\":true,"
               "\"preeditText\":\"nihongo\",\"caretStart\":0,\"caretEnd\":7}")
              .at("result")
              .at("ok")
              .flag());

    const Json r_ime_incompat = call(
        "KovaDev.applyIncrementalRefresh",
        "{\"sourceRevision\":\"rev_f5_v4b\",\"buildIdentity\":\"bld_f5_v4b\","
        "\"editCategory\":\"structure_sibling\","
        "\"controls\":["
        "{\"stableKey\":\"inst_input_primary\",\"widgetType\":\"Input\",\"schemaVersion\":3,"
        "\"childIndex\":0,\"sourceLine\":38,\"labelOrInitialText\":\"v3_clean\",\"width\":280}"
        "]}");
    const Json res_ime_incompat = r_ime_incompat.at("result");
    check(res_ime_incompat.at("actualStrategy").text() == "clean_reset_rebuild");
    check(res_ime_incompat.at("stateReset").flag());
    check(res_ime_incompat.at("imePreeditCanceledOnIncompatibility").flag());
    check(res_ime_incompat.at("gpuDeviceRecreationCount").number<int64_t>().value_or(-1) == 0);
    const uint64_t req_fence =
        res_ime_incompat.at("retireRequiredGpuFence").number<uint64_t>().value_or(0);
    check(req_fence >= 1u);
    check(res_ime_incompat.at("pendingRetiredGpuResources").number<int64_t>().value_or(0) > 0);

    // Before fence completes -> resources remain held; once fence completes -> safely reclaimed!
    if (req_fence > 1u) {
        const auto pre_fence = call(
            "KovaDev.advanceRefreshGpuFence",
            "{\"completedFence\":" + std::to_string(req_fence - 1u) + "}").at("result");
        check(pre_fence.at("reclaimedNow").number<int64_t>().value_or(-1) == 0);
    }
    const auto post_fence = call(
        "KovaDev.advanceRefreshGpuFence",
        "{\"completedFence\":" + std::to_string(req_fence) + "}").at("result");
    check(post_fence.at("reclaimedNow").number<int64_t>().value_or(0) > 0);
    check(post_fence.at("ledger").at("pendingRetiredGpuResources").number<int64_t>().value_or(-1) == 0);

    // 8. Page-level StateSchema or Initializer change MUST fall back to CleanResetRebuild (stateReset == true)
    const Json r_reset = call(
        "KovaDev.applyIncrementalRefresh",
        "{\"sourceRevision\":\"rev_f5_v5\",\"buildIdentity\":\"bld_f5_v5\","
        "\"editCategory\":\"state_schema\","
        "\"stateSchemaVersion\":2,\"initializerFingerprint\":99,"
        "\"prependedBannerText\":\"\"}");
    const Json res_reset = r_reset.at("result");
    check(res_reset.at("actualStrategy").text() == "clean_reset_rebuild");
    check(res_reset.at("stateReset").flag());
    check(res_reset.at("fallbackReason").text() == "state_schema_changed");
    check(session.active_process()->app_snapshot(tid).button_clicks == 0);
    check(session.active_process()->app_snapshot(tid).scroll_y == 0.0f);

    // Verify clean-start parity again after CleanResetRebuild!
    const Json r_parity2 = call("KovaDev.verifyCleanStartParity");
    check(r_parity2.at("result").at("ok").flag(), r_parity2.at("result").at("mismatchDetail").text());

    session.shutdown();
    std::cout << "[PASS] kova_cdp_incremental_refresh_tests (KOV-624 + KOV-978)\n";
    return 0;
}
