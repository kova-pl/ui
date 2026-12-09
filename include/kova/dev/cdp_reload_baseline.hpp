#pragma once

#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace kova::dev {

struct DevSceneFixtureSpec {
    std::string fixture_id = "default_main";
    std::string worktree_id;
    std::string entry_route = "/main";
    uint64_t initial_button_clicks = 0;
    std::string initial_input_text = "initial";
    float initial_scroll_y = 0.0f;
    bool initial_popup_open = false;
};

struct DevArtifactUpdateSpec {
    std::string worktree_id;
    std::string application_run_id;
    std::string source_revision;
    std::string build_identity;
    std::string resource_path;
    bool compile_verified = true;
    bool state_schema_compatible = true;
    bool allow_reset_fallback = false;
    bool simulate_startup_failure = false;
};

struct DevReloadOutcome {
    bool ok = false;
    int cdp_error_code = 0;
    std::string error_code;
    std::string strategy;
    std::string diagnostic;
    bool state_reset = false;
    bool fell_back_to_lkg = false;
    bool ime_ephemeral_preserved = false;
    bool side_effects_rolled_back = false;
    std::string active_run_id;
    std::string active_source_revision;
    std::string active_build_identity;
    uint64_t code_epoch = 1;
    uint64_t state_revision = 0;
    uint64_t frame_id = 0;
    std::string active_fixture_id;
};

// Manages deterministic Page.reload, controlled fixture entry, state-preserving refresh,
// clean process restart, and Last-Known-Good (LKG) startup failure recovery for a DevSession.
class DevReloadBaselineManager {
public:
    DevReloadBaselineManager(DevSession& session, CdpRouter& router);

    bool register_fixture(DevSceneFixtureSpec fixture, std::string* error_out = nullptr);
    [[nodiscard]] std::optional<DevSceneFixtureSpec> find_fixture(
        std::string_view fixture_id) const;

    // Enters a registered fixture on `target_id` (remounts scene with fresh node generations).
    DevReloadOutcome enter_fixture(std::string_view target_id, std::string_view fixture_id);

    // Deterministic Page.reload: resets UI state to active fixture baseline and invalidates old node handles.
    DevReloadOutcome page_reload(std::string_view target_id);

    // Independent dev-mode refresh or clean restart with LKG fallback on startup failure.
    DevReloadOutcome apply_update(const DevArtifactUpdateSpec& update,
                                  std::vector<CdpOutboundEvent>* out_events = nullptr);

    // Explicit clean new-process generation restart loading a specific build & optional fixture.
    DevReloadOutcome clean_restart(const DevArtifactUpdateSpec& spec,
                                   std::string_view fixture_id = {},
                                   std::vector<CdpOutboundEvent>* out_events = nullptr);

    [[nodiscard]] DevReloadOutcome last_outcome() const;

private:
    DevReloadOutcome apply_fixture_locked(DevHostProcess& proc,
                                          std::string_view target_id,
                                          const DevSceneFixtureSpec& fx,
                                          std::string strategy_label);
    void capture_lkg_if_valid_locked();

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpRouter& router_;
    std::unordered_map<std::string, DevSceneFixtureSpec> fixtures_;
    std::string active_fixture_id_ = "default_main";
    std::optional<DevHostLaunchConfig> lkg_config_;
    DevReloadOutcome last_outcome_{};
};

// Installs Page.reload and KovaDev.{registerFixture,enterFixture,refresh,cleanRestart,lastReloadOutcome}
// onto CdpRouter (chaining cleanly with existing KovaDev.getNodeProvenance).
void install_cdp_reload_baseline_handlers(CdpRouter& router, DevReloadBaselineManager& manager);

} // namespace kova::dev
