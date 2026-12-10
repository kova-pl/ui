#pragma once

#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_observation_barrier.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kova::dev {

// Decoupled code-loading mechanism (KOV-624 / UI F5 + UIR-05 / UIR-10 ADR).
// SameAbiFunctionPatch is NEVER default-enabled unless explicitly unlocked after verification!
enum class CodeLoaderMechanism : uint8_t {
    ConservativeModuleReload = 0,
    CleanProcessRestart = 1,
    SameAbiFunctionPatch = 2,
};

// Classification of incoming source/HIR edit batches.
enum class UiEditCategory : uint8_t {
    CopyEdit = 0,
    StyleEdit = 1,
    StructureSiblingEdit = 2,
    CallbackOrDerivedEdit = 3,
    StateSchemaEdit = 4,
    InitializerEdit = 5,
    IncompatibleAbiEdit = 6,
};

// Selected UI refresh strategy per ADR (keyed incremental patch vs clean reset rebuild).
enum class UiRefreshStrategy : uint8_t {
    KeyedIncrementalPatch = 0,
    CleanResetRebuild = 1,
};

[[nodiscard]] std::string_view to_string(CodeLoaderMechanism mech) noexcept;
[[nodiscard]] std::string_view to_string(UiEditCategory cat) noexcept;
[[nodiscard]] std::string_view to_string(UiRefreshStrategy strat) noexcept;

// Stable control matching triple: (stable_key, widget_type, schema_version).
// Controls are NEVER matched by array index, memory address, or source line number!
struct StableControlTriple {
    std::string stable_key;
    std::string widget_type;
    uint32_t schema_version = 1;

    bool operator==(const StableControlTriple&) const = default;
};

struct RefreshControlSpec {
    StableControlTriple identity;
    uint32_t child_index = 0;
    uint32_t source_line = 0;
    std::string label_or_initial_text;
    float width = 180.0f;
    std::string derived_key;
    uint64_t derived_fn_fingerprint = 0;
    std::string derived_prefix;
};

struct RefreshBatchSpec {
    std::string source_revision;
    std::string build_identity;
    UiEditCategory edit_category = UiEditCategory::CopyEdit;
    CodeLoaderMechanism requested_loader = CodeLoaderMechanism::ConservativeModuleReload;
    uint64_t state_schema_version = 1;
    uint64_t initializer_fingerprint = 1;
    bool abi_compatible = true;
    bool explicit_clean_reset = false;
    bool is_checkpoint = true;
    std::string prepended_banner_text;
    std::vector<RefreshControlSpec> controls;
};

struct LiveControlStateSnapshot {
    StableControlTriple identity;
    uint32_t child_index = 0;
    uint32_t source_line = 0;
    uint64_t mount_generation = 1;
    std::string text_value;
    uint32_t selection_start = 0;
    uint32_t selection_end = 0;
    float scroll_y = 0.0f;
    float width = 180.0f;
    std::string derived_output;

    // Active CJK/JP IME composition state migrated across compatible hot refresh (KOV-978).
    bool ime_composing = false;
    std::string ime_preedit_text;
    uint32_t ime_caret_start = 0;
    uint32_t ime_caret_end = 0;
};

struct HotRefreshResourceLedgerSnapshot {
    uint64_t shared_gpu_device_generation = 1;
    uint64_t glyph_atlas_generation = 1;
    uint32_t gpu_device_recreation_count = 0;
    uint32_t compatible_refresh_count = 0;
    uint32_t pending_retired_gpu_resources = 0;
    uint64_t retire_required_gpu_fence = 0;
    uint64_t completed_gpu_fence = 0;
    uint32_t reclaimed_gpu_resources_total = 0;
};

struct IncrementalRefreshReceipt {
    bool ok = false;
    UiRefreshStrategy actual_strategy = UiRefreshStrategy::KeyedIncrementalPatch;
    CodeLoaderMechanism actual_loader = CodeLoaderMechanism::ConservativeModuleReload;
    bool blocked_unverified_function_patch = false;
    bool claims_sub_ms_compile_to_frame = false; // Honest boundary: never claims 1ms compile == 1ms frame
    bool state_reset = false;
    std::string fallback_reason = "none";

    // KOV-978: Shared GPU/GlyphAtlas keepalive, fence-gated resource drain & IME preedit migration
    uint64_t shared_gpu_device_generation = 1;
    uint64_t glyph_atlas_generation = 1;
    uint32_t gpu_device_recreation_count = 0;
    uint32_t pending_retired_gpu_resources = 0;
    uint64_t retire_required_gpu_fence = 0;
    bool ime_preedit_preserved = false;
    bool ime_preedit_canceled_on_incompatibility = false;

    std::vector<std::string> reused_keys;
    std::vector<std::string> remounted_keys;
    std::vector<std::string> unmounted_keys;
    std::vector<std::string> invalidated_derived_keys;
    uint32_t recomputed_derived_count = 0;

    std::vector<LiveControlStateSnapshot> controls;
    BarrierMilestoneRecord barrier;
};

struct CleanStartParityReport {
    bool ok = false;
    bool rgba_match = false;
    bool semantic_match = false;
    std::string incremental_rgba_sha256;
    std::string cold_start_rgba_sha256;
    std::string mismatch_detail;
};

// ADR-selected Incremental Refresh Router decoupled from code-loading mechanism,
// enforcing shared GPU/GlyphAtlas keepalive, fence-gated old resource reclamation,
// active IME preedit migration, and F2 observation barrier synchronization (KOV-624, KOV-978).
class CdpIncrementalRefreshRouter {
public:
    CdpIncrementalRefreshRouter(DevSession& session,
                                CdpNativeCaptureManager& capture,
                                CdpObservationBarrierManager& barrier,
                                bool allow_verified_function_patch = false);

    // Seeds or mutates user transient state (input text, selection range, scroll_y) on a keyed control.
    bool set_control_transient_state(std::string_view target_id,
                                     std::string_view cdp_session_id,
                                     std::string_view stable_key,
                                     std::optional<std::string> text_value,
                                     std::optional<uint32_t> selection_start,
                                     std::optional<uint32_t> selection_end,
                                     std::optional<float> scroll_y);

    // Sets or clears active IME preedit composition state on a focused keyed control (KOV-978).
    bool set_control_ime_preedit(std::string_view target_id,
                                 std::string_view stable_key,
                                 bool composing,
                                 std::string preedit_text,
                                 uint32_t caret_start,
                                 uint32_t caret_end);

    // Advances completed GPU submission fence and reclaims retired buffers/textures safely (KOV-978).
    uint32_t advance_gpu_fence(uint64_t completed_fence);
    [[nodiscard]] HotRefreshResourceLedgerSnapshot resource_ledger_snapshot() const;

    // Routes an incoming edit batch to KeyedIncrementalPatch or CleanResetRebuild, syncs native
    // controls, invalidates & recomputes modified derived functions, and crosses the F2 frame barrier.
    IncrementalRefreshReceipt apply_refresh(const RefreshBatchSpec& batch,
                                            std::string_view target_id,
                                            std::string_view cdp_session_id);

    // Spins up an independent clean cold-start DevSession with the current active spec & legitimate
    // preserved user state, verifying 100% RGBA pixel SHA-256 + semantic DOM/control state parity.
    CleanStartParityReport verify_clean_start_parity(
        std::string_view target_id,
        std::string_view cdp_session_id,
        const DevSession::AdapterFactory& clean_adapter_factory);

    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    [[nodiscard]] std::vector<LiveControlStateSnapshot> live_controls_snapshot() const;
    [[nodiscard]] bool allow_verified_function_patch() const noexcept {
        return allow_verified_function_patch_;
    }

private:
    struct DerivedCacheEntry {
        uint64_t fn_fingerprint = 0;
        uint64_t input_revision = 0;
        std::string cached_output;
    };

    void ensure_default_controls_seeded_locked(DevHostProcess& proc, std::string_view target_id);
    std::string compute_derived_value_locked(const RefreshControlSpec& spec,
                                             const MinimalDevAppSnapshot& app_snap);
    void sync_controls_to_native_host_locked(DevHostProcess& proc,
                                             std::string_view target_id,
                                             std::string_view cdp_session_id,
                                             bool state_was_reset);

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpNativeCaptureManager& capture_;
    CdpObservationBarrierManager& barrier_;
    bool allow_verified_function_patch_ = false;

    bool seeded_ = false;
    uint64_t active_state_schema_version_ = 1;
    uint64_t active_initializer_fingerprint_ = 1;
    uint64_t next_mount_generation_ = 1;
    uint64_t input_state_revision_ = 1;
    std::string active_prepended_banner_;
    RefreshBatchSpec last_applied_spec_{};

    // KOV-978: Shared GPU/GlyphAtlas keepalive & fence-gated reclamation ledger
    HotRefreshResourceLedgerSnapshot gpu_ledger_{};
    uint64_t next_submit_gpu_fence_ = 1;

    // Ordered stable keys for deterministic serialization; lookup strictly by StableControlTriple!
    std::vector<LiveControlStateSnapshot> live_controls_;
    std::unordered_map<std::string, DerivedCacheEntry> derived_cache_;
};

// Installs KovaDev.{getIncrementalRefreshPolicy,setControlTransientState,setControlImePreedit,
// advanceRefreshGpuFence,getHotRefreshResourceLedger,applyIncrementalRefresh,verifyCleanStartParity}.
void install_cdp_incremental_refresh_handlers(
    CdpRouter& router,
    CdpIncrementalRefreshRouter& refresh_router,
    DevSession::AdapterFactory clean_adapter_factory = {});

} // namespace kova::dev
