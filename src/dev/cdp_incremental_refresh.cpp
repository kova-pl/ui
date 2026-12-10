#include "kova/dev/cdp_incremental_refresh.hpp"

#include <algorithm>
#include <cstdio>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;

void append_json_escaped(std::string& out, std::string_view text) {
    out.push_back('"');
    for (unsigned char ch : text) {
        switch (ch) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (ch < 0x20) {
                char buf[7];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(ch));
                out += buf;
            } else {
                out.push_back(static_cast<char>(ch));
            }
            break;
        }
    }
    out.push_back('"');
}

std::string json_quote(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    append_json_escaped(out, s);
    return out;
}

std::string format_string_array_json(const std::vector<std::string>& items) {
    std::string out = "[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += ",";
        out += json_quote(items[i]);
    }
    out += "]";
    return out;
}

UiEditCategory parse_edit_category(std::string_view raw) {
    if (raw == "copy") return UiEditCategory::CopyEdit;
    if (raw == "style") return UiEditCategory::StyleEdit;
    if (raw == "structure_sibling") return UiEditCategory::StructureSiblingEdit;
    if (raw == "callback_or_derived") return UiEditCategory::CallbackOrDerivedEdit;
    if (raw == "state_schema") return UiEditCategory::StateSchemaEdit;
    if (raw == "initializer") return UiEditCategory::InitializerEdit;
    if (raw == "incompatible_abi") return UiEditCategory::IncompatibleAbiEdit;
    return UiEditCategory::CopyEdit;
}

CodeLoaderMechanism parse_loader_mechanism(std::string_view raw) {
    if (raw == "same_abi_function_patch") return CodeLoaderMechanism::SameAbiFunctionPatch;
    if (raw == "clean_process_restart") return CodeLoaderMechanism::CleanProcessRestart;
    return CodeLoaderMechanism::ConservativeModuleReload;
}

std::string format_ledger_json(const HotRefreshResourceLedgerSnapshot& l) {
    std::string out = "{";
    out += "\"sharedGpuDeviceGeneration\":" + std::to_string(l.shared_gpu_device_generation);
    out += ",\"glyphAtlasGeneration\":" + std::to_string(l.glyph_atlas_generation);
    out += ",\"gpuDeviceRecreationCount\":" + std::to_string(l.gpu_device_recreation_count);
    out += ",\"compatibleRefreshCount\":" + std::to_string(l.compatible_refresh_count);
    out += ",\"pendingRetiredGpuResources\":" + std::to_string(l.pending_retired_gpu_resources);
    out += ",\"retireRequiredGpuFence\":" + std::to_string(l.retire_required_gpu_fence);
    out += ",\"completedGpuFence\":" + std::to_string(l.completed_gpu_fence);
    out += ",\"reclaimedGpuResourcesTotal\":" + std::to_string(l.reclaimed_gpu_resources_total);
    out += "}";
    return out;
}

std::string format_receipt_json(const IncrementalRefreshReceipt& r) {
    std::string out = "{";
    out += "\"ok\":" + std::string(r.ok ? "true" : "false");
    out += ",\"actualStrategy\":" + json_quote(to_string(r.actual_strategy));
    out += ",\"actualLoader\":" + json_quote(to_string(r.actual_loader));
    out += ",\"blockedUnverifiedFunctionPatch\":" +
           std::string(r.blocked_unverified_function_patch ? "true" : "false");
    out += ",\"claimsSubMsCompileToFrame\":" +
           std::string(r.claims_sub_ms_compile_to_frame ? "true" : "false");
    out += ",\"stateReset\":" + std::string(r.state_reset ? "true" : "false");
    out += ",\"fallbackReason\":" + json_quote(r.fallback_reason);
    out += ",\"sharedGpuDeviceGeneration\":" + std::to_string(r.shared_gpu_device_generation);
    out += ",\"glyphAtlasGeneration\":" + std::to_string(r.glyph_atlas_generation);
    out += ",\"gpuDeviceRecreationCount\":" + std::to_string(r.gpu_device_recreation_count);
    out += ",\"pendingRetiredGpuResources\":" + std::to_string(r.pending_retired_gpu_resources);
    out += ",\"retireRequiredGpuFence\":" + std::to_string(r.retire_required_gpu_fence);
    out += ",\"imePreeditPreserved\":" + std::string(r.ime_preedit_preserved ? "true" : "false");
    out += ",\"imePreeditCanceledOnIncompatibility\":" +
           std::string(r.ime_preedit_canceled_on_incompatibility ? "true" : "false");
    out += ",\"reusedKeys\":" + format_string_array_json(r.reused_keys);
    out += ",\"remountedKeys\":" + format_string_array_json(r.remounted_keys);
    out += ",\"unmountedKeys\":" + format_string_array_json(r.unmounted_keys);
    out += ",\"invalidatedDerivedKeys\":" + format_string_array_json(r.invalidated_derived_keys);
    out += ",\"recomputedDerivedCount\":" + std::to_string(r.recomputed_derived_count);
    out += ",\"controls\":[";
    for (size_t i = 0; i < r.controls.size(); ++i) {
        if (i > 0) out += ",";
        const auto& c = r.controls[i];
        out += "{\"stableKey\":" + json_quote(c.identity.stable_key);
        out += ",\"widgetType\":" + json_quote(c.identity.widget_type);
        out += ",\"schemaVersion\":" + std::to_string(c.identity.schema_version);
        out += ",\"childIndex\":" + std::to_string(c.child_index);
        out += ",\"sourceLine\":" + std::to_string(c.source_line);
        out += ",\"mountGeneration\":" + std::to_string(c.mount_generation);
        out += ",\"textValue\":" + json_quote(c.text_value);
        out += ",\"selectionStart\":" + std::to_string(c.selection_start);
        out += ",\"selectionEnd\":" + std::to_string(c.selection_end);
        out += ",\"scrollY\":" + std::to_string(c.scroll_y);
        out += ",\"width\":" + std::to_string(c.width);
        out += ",\"imeComposing\":" + std::string(c.ime_composing ? "true" : "false");
        out += ",\"imePreeditText\":" + json_quote(c.ime_preedit_text);
        out += ",\"imeCaretStart\":" + std::to_string(c.ime_caret_start);
        out += ",\"imeCaretEnd\":" + std::to_string(c.ime_caret_end);
        out += ",\"derivedOutput\":" + json_quote(c.derived_output) + "}";
    }
    out += "]";
    out += ",\"barrier\":{";
    out += "\"stage\":" + json_quote(r.barrier.stage);
    out += ",\"status\":" + json_quote(r.barrier.status);
    out += ",\"buildIdentity\":" + json_quote(r.barrier.build_identity);
    out += ",\"sourceRevision\":" + json_quote(r.barrier.source_revision);
    out += ",\"codeEpoch\":" + std::to_string(r.barrier.code_epoch);
    out += ",\"stateRevision\":" + std::to_string(r.barrier.state_revision);
    out += ",\"frameId\":" + std::to_string(r.barrier.frame_id);
    out += ",\"contentSha256\":" + json_quote(r.barrier.content_sha256);
    out += ",\"envelope\":" +
           (r.barrier.observation_envelope_json.empty() ? "null"
                                                        : r.barrier.observation_envelope_json);
    out += "}}";
    return out;
}

} // namespace

std::string_view to_string(CodeLoaderMechanism mech) noexcept {
    switch (mech) {
    case CodeLoaderMechanism::ConservativeModuleReload: return "conservative_module_reload";
    case CodeLoaderMechanism::CleanProcessRestart: return "clean_process_restart";
    case CodeLoaderMechanism::SameAbiFunctionPatch: return "same_abi_function_patch";
    }
    return "conservative_module_reload";
}

std::string_view to_string(UiEditCategory cat) noexcept {
    switch (cat) {
    case UiEditCategory::CopyEdit: return "copy";
    case UiEditCategory::StyleEdit: return "style";
    case UiEditCategory::StructureSiblingEdit: return "structure_sibling";
    case UiEditCategory::CallbackOrDerivedEdit: return "callback_or_derived";
    case UiEditCategory::StateSchemaEdit: return "state_schema";
    case UiEditCategory::InitializerEdit: return "initializer";
    case UiEditCategory::IncompatibleAbiEdit: return "incompatible_abi";
    }
    return "copy";
}

std::string_view to_string(UiRefreshStrategy strat) noexcept {
    switch (strat) {
    case UiRefreshStrategy::KeyedIncrementalPatch: return "keyed_incremental_patch";
    case UiRefreshStrategy::CleanResetRebuild: return "clean_reset_rebuild";
    }
    return "keyed_incremental_patch";
}

CdpIncrementalRefreshRouter::CdpIncrementalRefreshRouter(DevSession& session,
                                                         CdpNativeCaptureManager& capture,
                                                         CdpObservationBarrierManager& barrier,
                                                         bool allow_verified_function_patch)
    : session_(session),
      capture_(capture),
      barrier_(barrier),
      allow_verified_function_patch_(allow_verified_function_patch) {}

void CdpIncrementalRefreshRouter::ensure_default_controls_seeded_locked(
    DevHostProcess& proc,
    std::string_view target_id) {
    if (seeded_) return;
    const auto app = proc.app_snapshot(target_id);
    const float w = static_cast<float>(proc.config().window_width > 0 ? proc.config().window_width : 720);

    live_controls_.clear();
    live_controls_.push_back(LiveControlStateSnapshot{
        .identity = {"inst_header_0", "Header", 1},
        .child_index = 0,
        .source_line = 14,
        .mount_generation = next_mount_generation_++,
        .text_value = app.loaded_resource_label,
        .width = w - 32.0f,
    });
    live_controls_.push_back(LiveControlStateSnapshot{
        .identity = {"inst_btn_increment", "Button", 1},
        .child_index = 1,
        .source_line = 18,
        .mount_generation = next_mount_generation_++,
        .text_value = "Clicks: " + std::to_string(app.button_clicks),
        .width = app.button_width,
        .derived_output = "Clicks: " + std::to_string(app.button_clicks),
    });
    live_controls_.push_back(LiveControlStateSnapshot{
        .identity = {"inst_input_primary", "Input", 1},
        .child_index = 2,
        .source_line = 23,
        .mount_generation = next_mount_generation_++,
        .text_value = app.input_text,
        .selection_start = app.selection_start,
        .selection_end = app.selection_end,
        .width = 280.0f,
    });
    live_controls_.push_back(LiveControlStateSnapshot{
        .identity = {"inst_scroll_0", "Scroll", 1},
        .child_index = 3,
        .source_line = 27,
        .mount_generation = next_mount_generation_++,
        .scroll_y = app.scroll_y,
        .width = 320.0f,
    });

    derived_cache_["button_summary"] = DerivedCacheEntry{
        .fn_fingerprint = 1,
        .input_revision = input_state_revision_,
        .cached_output = "Clicks: " + std::to_string(app.button_clicks),
    };

    last_applied_spec_.source_revision = proc.config().source_revision;
    last_applied_spec_.build_identity = proc.config().build_identity;
    last_applied_spec_.state_schema_version = active_state_schema_version_;
    last_applied_spec_.initializer_fingerprint = active_initializer_fingerprint_;
    last_applied_spec_.controls = {
        RefreshControlSpec{.identity = {"inst_header_0", "Header", 1},
                           .child_index = 0,
                           .source_line = 14,
                           .label_or_initial_text = app.loaded_resource_label,
                           .width = w - 32.0f},
        RefreshControlSpec{.identity = {"inst_btn_increment", "Button", 1},
                           .child_index = 1,
                           .source_line = 18,
                           .label_or_initial_text = "Clicks: 0",
                           .width = 180.0f,
                           .derived_key = "button_summary",
                           .derived_fn_fingerprint = 1,
                           .derived_prefix = "Clicks: "},
        RefreshControlSpec{.identity = {"inst_input_primary", "Input", 1},
                           .child_index = 2,
                           .source_line = 23,
                           .label_or_initial_text = "initial",
                           .width = 280.0f},
        RefreshControlSpec{.identity = {"inst_scroll_0", "Scroll", 1},
                           .child_index = 3,
                           .source_line = 27,
                           .width = 320.0f},
    };
    seeded_ = true;
}

std::string CdpIncrementalRefreshRouter::compute_derived_value_locked(
    const RefreshControlSpec& spec,
    const MinimalDevAppSnapshot& app_snap) {
    const std::string prefix = spec.derived_prefix.empty() ? "Clicks: " : spec.derived_prefix;
    std::string input_val = app_snap.input_text;
    for (const auto& c : live_controls_) {
        if (c.identity.widget_type == "Input") {
            input_val = c.text_value;
            break;
        }
    }
    return prefix + std::to_string(app_snap.button_clicks) + " [" + input_val + "]";
}

void CdpIncrementalRefreshRouter::sync_controls_to_native_host_locked(
    DevHostProcess& proc,
    std::string_view target_id,
    std::string_view cdp_session_id,
    bool state_was_reset) {
    auto dispatch_act = [&](std::string_view action, std::string_view payload) {
        HostMessageEnvelope env;
        env.application_run_id = proc.config().application_run_id;
        env.target_id = std::string(target_id);
        env.cdp_session_id = std::string(cdp_session_id);
        env.process_generation = proc.process_generation();
        env.method = std::string(action);
        env.payload = std::string(payload);
        (void)proc.dispatch_message(env);
    };

    if (state_was_reset) {
        std::string reset_input = "initial";
        for (const auto& c : live_controls_) {
            if (c.identity.widget_type == "Input") {
                reset_input = c.text_value;
                break;
            }
        }
        const std::string fx = "clean_reset\n/main\n0\n0.0\n0\n" + reset_input;
        dispatch_act("scene.apply_fixture", fx);
    }

    dispatch_act("scene.prepend_banner", active_prepended_banner_);

    for (const auto& c : live_controls_) {
        if (c.identity.widget_type == "Header") {
            if (!c.text_value.empty()) {
                dispatch_act("header.set_text", c.text_value);
            }
        } else if (c.identity.widget_type == "Button") {
            dispatch_act("button.set_width", std::to_string(c.width));
            const std::string lbl = !c.derived_output.empty() ? c.derived_output : c.text_value;
            if (!lbl.empty()) {
                dispatch_act("button.set_label", lbl);
            }
        } else if (c.identity.widget_type == "Input") {
            dispatch_act("input.set_text", c.text_value);
            dispatch_act("input.set_selection",
                         std::to_string(c.selection_start) + ":" + std::to_string(c.selection_end));
        } else if (c.identity.widget_type == "Scroll") {
            dispatch_act("scroll.set_y", std::to_string(c.scroll_y));
        }
    }
}

bool CdpIncrementalRefreshRouter::set_control_transient_state(
    std::string_view target_id,
    std::string_view cdp_session_id,
    std::string_view stable_key,
    std::optional<std::string> text_value,
    std::optional<uint32_t> selection_start,
    std::optional<uint32_t> selection_end,
    std::optional<float> scroll_y) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) return false;
    ensure_default_controls_seeded_locked(*proc, target_id);

    for (auto& c : live_controls_) {
        if (c.identity.stable_key == stable_key) {
            if (text_value.has_value()) {
                c.text_value = *text_value;
                ++input_state_revision_;
            }
            if (selection_start.has_value()) c.selection_start = *selection_start;
            if (selection_end.has_value()) c.selection_end = *selection_end;
            if (scroll_y.has_value()) c.scroll_y = *scroll_y;
            sync_controls_to_native_host_locked(*proc, target_id, cdp_session_id, false);
            return true;
        }
    }
    return false;
}

bool CdpIncrementalRefreshRouter::set_control_ime_preedit(
    std::string_view target_id,
    std::string_view stable_key,
    bool composing,
    std::string preedit_text,
    uint32_t caret_start,
    uint32_t caret_end) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) return false;
    ensure_default_controls_seeded_locked(*proc, target_id);

    for (auto& c : live_controls_) {
        if (c.identity.stable_key == stable_key) {
            c.ime_composing = composing;
            c.ime_preedit_text = composing ? std::move(preedit_text) : std::string{};
            c.ime_caret_start = composing ? caret_start : 0u;
            c.ime_caret_end = composing ? caret_end : 0u;
            return true;
        }
    }
    return false;
}

uint32_t CdpIncrementalRefreshRouter::advance_gpu_fence(uint64_t completed_fence) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (completed_fence > gpu_ledger_.completed_gpu_fence) {
        gpu_ledger_.completed_gpu_fence = completed_fence;
    }
    if (gpu_ledger_.pending_retired_gpu_resources > 0 &&
        gpu_ledger_.completed_gpu_fence >= gpu_ledger_.retire_required_gpu_fence) {
        const uint32_t freed = gpu_ledger_.pending_retired_gpu_resources;
        gpu_ledger_.pending_retired_gpu_resources = 0;
        gpu_ledger_.reclaimed_gpu_resources_total += freed;
        return freed;
    }
    return 0;
}

HotRefreshResourceLedgerSnapshot CdpIncrementalRefreshRouter::resource_ledger_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return gpu_ledger_;
}

IncrementalRefreshReceipt CdpIncrementalRefreshRouter::apply_refresh(
    const RefreshBatchSpec& batch,
    std::string_view target_id,
    std::string_view cdp_session_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    IncrementalRefreshReceipt receipt;
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        receipt.ok = false;
        receipt.fallback_reason = "no_active_process";
        return receipt;
    }
    ensure_default_controls_seeded_locked(*proc, target_id);

    // 1. Decouple code-loading mechanism from UI refresh strategy (KOV-624 / UIR-05 guard).
    if (!batch.abi_compatible || batch.edit_category == UiEditCategory::IncompatibleAbiEdit) {
        receipt.actual_loader = CodeLoaderMechanism::CleanProcessRestart;
        receipt.blocked_unverified_function_patch =
            (batch.requested_loader == CodeLoaderMechanism::SameAbiFunctionPatch);
    } else if (batch.requested_loader == CodeLoaderMechanism::SameAbiFunctionPatch &&
               !allow_verified_function_patch_) {
        receipt.actual_loader = CodeLoaderMechanism::ConservativeModuleReload;
        receipt.blocked_unverified_function_patch = true;
    } else {
        receipt.actual_loader = batch.requested_loader;
        receipt.blocked_unverified_function_patch = false;
    }
    receipt.claims_sub_ms_compile_to_frame = false;

    const std::vector<RefreshControlSpec> effective_specs =
        batch.controls.empty() ? last_applied_spec_.controls : batch.controls;

    // 2. Route edit category + schema/initializer compatibility + active IME compatibility (KOV-978).
    bool needs_clean_reset = false;
    if (batch.explicit_clean_reset) {
        needs_clean_reset = true;
        receipt.fallback_reason = "explicit_clean_reset";
    } else if (!batch.abi_compatible || batch.edit_category == UiEditCategory::IncompatibleAbiEdit) {
        needs_clean_reset = true;
        receipt.fallback_reason = "incompatible_abi";
    } else if (batch.state_schema_version != active_state_schema_version_ ||
               batch.edit_category == UiEditCategory::StateSchemaEdit) {
        needs_clean_reset = true;
        receipt.fallback_reason = "state_schema_changed";
    } else if (batch.initializer_fingerprint != active_initializer_fingerprint_ ||
               batch.edit_category == UiEditCategory::InitializerEdit) {
        needs_clean_reset = true;
        receipt.fallback_reason = "initializer_changed";
    } else {
        // KOV-978: Check if any control currently composing active IME preedit suffered an incompatible
        // signature/schema change or removal; if so, explicitly cancel/commit IME and degrade to full rebuild!
        for (const auto& old_c : live_controls_) {
            if (!old_c.ime_composing) continue;
            bool compatible_found = false;
            for (const auto& spec : effective_specs) {
                if (spec.identity == old_c.identity) {
                    compatible_found = true;
                    break;
                }
            }
            if (!compatible_found) {
                needs_clean_reset = true;
                receipt.ime_preedit_canceled_on_incompatibility = true;
                receipt.fallback_reason = "active_ime_control_incompatible_signature";
                break;
            }
        }
    }

    if (needs_clean_reset) {
        receipt.actual_strategy = UiRefreshStrategy::CleanResetRebuild;
        receipt.state_reset = true;
        uint32_t retired_gpu_objs = 0;
        for (const auto& old_c : live_controls_) {
            if (old_c.ime_composing) {
                receipt.ime_preedit_canceled_on_incompatibility = true;
            }
            receipt.unmounted_keys.push_back(old_c.identity.stable_key);
            ++retired_gpu_objs;
        }
        for (const auto& [dk, _] : derived_cache_) {
            receipt.invalidated_derived_keys.push_back(dk);
        }
        // KOV-978: Shared GPU Device & GlyphAtlas survive even across module/page rebuilds (zero recreation),
        // while old per-view vertex/texture buffers wait on pending GPU submission fence before release!
        if (retired_gpu_objs > 0) {
            const uint64_t submit_fence = next_submit_gpu_fence_++;
            gpu_ledger_.pending_retired_gpu_resources += retired_gpu_objs;
            gpu_ledger_.retire_required_gpu_fence =
                std::max(gpu_ledger_.retire_required_gpu_fence, submit_fence);
        }

        derived_cache_.clear();
        live_controls_.clear();

        active_state_schema_version_ = batch.state_schema_version;
        active_initializer_fingerprint_ = batch.initializer_fingerprint;
        active_prepended_banner_ = batch.prepended_banner_text;
        ++input_state_revision_;

        for (const auto& spec : effective_specs) {
            LiveControlStateSnapshot slot;
            slot.identity = spec.identity;
            slot.child_index = spec.child_index;
            slot.source_line = spec.source_line;
            slot.mount_generation = next_mount_generation_++;
            slot.text_value = spec.label_or_initial_text;
            slot.selection_start = 0;
            slot.selection_end = 0;
            slot.scroll_y = 0.0f;
            slot.width = spec.width > 0.0f ? spec.width : 180.0f;
            receipt.remounted_keys.push_back(slot.identity.stable_key);
            live_controls_.push_back(std::move(slot));
        }

        sync_controls_to_native_host_locked(*proc, target_id, cdp_session_id, true);
        const auto reset_app = proc->app_snapshot(target_id);
        for (size_t i = 0; i < effective_specs.size(); ++i) {
            const auto& spec = effective_specs[i];
            if (!spec.derived_key.empty()) {
                const std::string val = compute_derived_value_locked(spec, reset_app);
                live_controls_[i].derived_output = val;
                derived_cache_[spec.derived_key] = DerivedCacheEntry{
                    .fn_fingerprint = spec.derived_fn_fingerprint,
                    .input_revision = input_state_revision_,
                    .cached_output = val,
                };
                ++receipt.recomputed_derived_count;
            }
        }
        sync_controls_to_native_host_locked(*proc, target_id, cdp_session_id, false);
    } else {
        receipt.actual_strategy = UiRefreshStrategy::KeyedIncrementalPatch;
        receipt.state_reset = false;
        receipt.fallback_reason = "none";
        active_prepended_banner_ = batch.prepended_banner_text;
        ++gpu_ledger_.compatible_refresh_count;

        std::vector<LiveControlStateSnapshot> next_controls;
        next_controls.reserve(effective_specs.size());
        std::vector<bool> old_matched(live_controls_.size(), false);

        for (const auto& spec : effective_specs) {
            // CRITICAL: Match strictly by StableControlTriple (stable_key, widget_type, schema_version)!
            std::optional<size_t> match_idx;
            for (size_t j = 0; j < live_controls_.size(); ++j) {
                if (!old_matched[j] && live_controls_[j].identity == spec.identity) {
                    match_idx = j;
                    old_matched[j] = true;
                    break;
                }
            }

            if (match_idx.has_value()) {
                LiveControlStateSnapshot reused = live_controls_[*match_idx];
                reused.child_index = spec.child_index;
                reused.source_line = spec.source_line;
                if (spec.width > 0.0f) {
                    reused.width = spec.width;
                }
                if (reused.identity.widget_type != "Input" &&
                    reused.identity.widget_type != "Scroll" &&
                    !spec.label_or_initial_text.empty()) {
                    reused.text_value = spec.label_or_initial_text;
                }
                if (reused.ime_composing) {
                    receipt.ime_preedit_preserved = true;
                }
                receipt.reused_keys.push_back(reused.identity.stable_key);
                next_controls.push_back(std::move(reused));
            } else {
                LiveControlStateSnapshot fresh;
                fresh.identity = spec.identity;
                fresh.child_index = spec.child_index;
                fresh.source_line = spec.source_line;
                fresh.mount_generation = next_mount_generation_++;
                fresh.text_value = spec.label_or_initial_text;
                fresh.selection_start = 0;
                fresh.selection_end = 0;
                fresh.scroll_y = 0.0f;
                fresh.width = spec.width > 0.0f ? spec.width : 180.0f;
                receipt.remounted_keys.push_back(fresh.identity.stable_key);
                next_controls.push_back(std::move(fresh));
            }
        }

        uint32_t retired_unmounted = 0;
        for (size_t j = 0; j < live_controls_.size(); ++j) {
            if (!old_matched[j]) {
                receipt.unmounted_keys.push_back(live_controls_[j].identity.stable_key);
                ++retired_unmounted;
            }
        }
        if (retired_unmounted > 0) {
            const uint64_t submit_fence = next_submit_gpu_fence_++;
            gpu_ledger_.pending_retired_gpu_resources += retired_unmounted;
            gpu_ledger_.retire_required_gpu_fence =
                std::max(gpu_ledger_.retire_required_gpu_fence, submit_fence);
        }
        live_controls_ = std::move(next_controls);

        const auto cur_app = proc->app_snapshot(target_id);
        for (size_t i = 0; i < effective_specs.size(); ++i) {
            const auto& spec = effective_specs[i];
            if (spec.derived_key.empty()) continue;

            auto cit = derived_cache_.find(spec.derived_key);
            const bool force_invalidate =
                (batch.edit_category == UiEditCategory::CallbackOrDerivedEdit) ||
                (cit == derived_cache_.end()) ||
                (cit->second.fn_fingerprint != spec.derived_fn_fingerprint) ||
                (cit->second.input_revision != input_state_revision_);

            if (force_invalidate) {
                receipt.invalidated_derived_keys.push_back(spec.derived_key);
                const std::string recomputed = compute_derived_value_locked(spec, cur_app);
                derived_cache_[spec.derived_key] = DerivedCacheEntry{
                    .fn_fingerprint = spec.derived_fn_fingerprint,
                    .input_revision = input_state_revision_,
                    .cached_output = recomputed,
                };
                live_controls_[i].derived_output = recomputed;
                ++receipt.recomputed_derived_count;
            } else {
                live_controls_[i].derived_output = cit->second.cached_output;
            }
        }

        sync_controls_to_native_host_locked(*proc, target_id, cdp_session_id, false);
    }

    last_applied_spec_ = batch;
    last_applied_spec_.controls = effective_specs;
    if (last_applied_spec_.source_revision.empty()) {
        last_applied_spec_.source_revision = proc->config().source_revision;
    }
    if (last_applied_spec_.build_identity.empty()) {
        last_applied_spec_.build_identity = proc->config().build_identity;
    }

    receipt.shared_gpu_device_generation = gpu_ledger_.shared_gpu_device_generation;
    receipt.glyph_atlas_generation = gpu_ledger_.glyph_atlas_generation;
    receipt.gpu_device_recreation_count = gpu_ledger_.gpu_device_recreation_count;
    receipt.pending_retired_gpu_resources = gpu_ledger_.pending_retired_gpu_resources;
    receipt.retire_required_gpu_fence = gpu_ledger_.retire_required_gpu_fence;

    // 3. Connect directly to KOV-617 F2 Observation Barrier!
    const auto milestones = barrier_.publish_build_burst(
        {PendingBuildBatch{
            .source_revision = last_applied_spec_.source_revision,
            .build_identity = last_applied_spec_.build_identity,
            .is_checkpoint = batch.is_checkpoint,
        }},
        target_id,
        cdp_session_id);

    receipt.ok = !milestones.empty() && (milestones.back().status == "ready");
    if (!milestones.empty()) {
        receipt.barrier = milestones.back();
    }
    receipt.controls = live_controls_;
    return receipt;
}

CleanStartParityReport CdpIncrementalRefreshRouter::verify_clean_start_parity(
    std::string_view target_id,
    std::string_view cdp_session_id,
    const DevSession::AdapterFactory& clean_adapter_factory) {
    std::lock_guard<std::mutex> lock(mutex_);
    CleanStartParityReport report;
    auto* live_proc = session_.active_process();
    if (!live_proc || live_proc->state() != DevHostLifecycleState::Ready) {
        report.mismatch_detail = "no_active_live_process";
        return report;
    }
    ensure_default_controls_seeded_locked(*live_proc, target_id);

    const auto inc_cap = capture_.capture_target_frame(*live_proc, target_id, cdp_session_id);
    if (!inc_cap.ok) {
        report.mismatch_detail = "incremental_capture_failed:" + inc_cap.error_code;
        return report;
    }
    report.incremental_rgba_sha256 = inc_cap.rgba_sha256;

    DevSession::AdapterFactory factory = clean_adapter_factory;
    if (!factory) {
        factory = []() { return std::make_unique<HeadlessDevHostAdapter>(false); };
    }

    DevSession cold_session(
        live_proc->config().worktree_id,
        live_proc->config().worktree_root,
        live_proc->config().app_name,
        std::move(factory));

    DevHostLaunchConfig cold_cfg = live_proc->config();
    cold_cfg.application_run_id = live_proc->config().application_run_id + "_cold_parity";
    cold_cfg.run_token = live_proc->config().run_token + "_cold";
    if (!cold_session.launch(cold_cfg, nullptr)) {
        report.mismatch_detail = "cold_start_launch_failed";
        return report;
    }
    auto* cold_proc = cold_session.active_process();
    const std::string cold_tid = cold_proc->live_windows().front().target_id;
    const auto cold_sess = cold_proc->attach_cdp_session(cold_tid, "controller");
    const std::string cold_sid = cold_sess ? cold_sess->cdp_session_id : "";

    auto dispatch_cold = [&](std::string_view action, std::string_view payload) {
        HostMessageEnvelope env;
        env.application_run_id = cold_proc->config().application_run_id;
        env.target_id = cold_tid;
        env.cdp_session_id = cold_sid;
        env.process_generation = cold_proc->process_generation();
        env.method = std::string(action);
        env.payload = std::string(payload);
        (void)cold_proc->dispatch_message(env);
    };

    const auto live_app = live_proc->app_snapshot(target_id);
    for (uint64_t k = 0; k < live_app.button_clicks; ++k) {
        dispatch_cold("button.click", "");
    }
    if (live_app.popup_open) {
        dispatch_cold("popup.open", "Kova Dev Popup");
    }
    dispatch_cold("scene.prepend_banner", active_prepended_banner_);
    for (const auto& c : live_controls_) {
        if (c.identity.widget_type == "Header" && !c.text_value.empty()) {
            dispatch_cold("header.set_text", c.text_value);
        } else if (c.identity.widget_type == "Button") {
            dispatch_cold("button.set_width", std::to_string(c.width));
            const std::string lbl = !c.derived_output.empty() ? c.derived_output : c.text_value;
            if (!lbl.empty()) {
                dispatch_cold("button.set_label", lbl);
            }
        } else if (c.identity.widget_type == "Input") {
            dispatch_cold("input.set_text", c.text_value);
            dispatch_cold("input.set_selection",
                          std::to_string(c.selection_start) + ":" + std::to_string(c.selection_end));
        } else if (c.identity.widget_type == "Scroll") {
            dispatch_cold("scroll.set_y", std::to_string(c.scroll_y));
        }
    }

    CdpNativeCaptureManager cold_capture(cold_session);
    cold_capture.configure_headless_capture(capture_.headless_capture_config());
    const auto cold_cap = cold_capture.capture_target_frame(*cold_proc, cold_tid, cold_sid);
    if (!cold_cap.ok) {
        report.mismatch_detail = "cold_capture_failed:" + cold_cap.error_code;
        return report;
    }
    report.cold_start_rgba_sha256 = cold_cap.rgba_sha256;
    report.rgba_match = (report.incremental_rgba_sha256 == report.cold_start_rgba_sha256);

    const auto inc_nodes = live_proc->inspect_scene_nodes(target_id);
    const auto cold_nodes = cold_proc->inspect_scene_nodes(cold_tid);
    const auto cold_app = cold_proc->app_snapshot(cold_tid);

    bool sem_ok = (inc_nodes.size() == cold_nodes.size()) &&
                  (live_app.input_text == cold_app.input_text) &&
                  (live_app.selection_start == cold_app.selection_start) &&
                  (live_app.selection_end == cold_app.selection_end) &&
                  (live_app.scroll_y == cold_app.scroll_y);
    if (!sem_ok) {
        report.mismatch_detail = "app_snapshot_or_node_count_mismatch";
    } else {
        for (size_t i = 0; i < inc_nodes.size(); ++i) {
            if (inc_nodes[i].role != cold_nodes[i].role ||
                inc_nodes[i].name != cold_nodes[i].name ||
                inc_nodes[i].value != cold_nodes[i].value ||
                inc_nodes[i].local_x != cold_nodes[i].local_x ||
                inc_nodes[i].local_y != cold_nodes[i].local_y ||
                inc_nodes[i].width != cold_nodes[i].width ||
                inc_nodes[i].height != cold_nodes[i].height ||
                inc_nodes[i].scroll_y != cold_nodes[i].scroll_y) {
                sem_ok = false;
                report.mismatch_detail = "node_semantic_mismatch_at_" + std::to_string(i);
                break;
            }
        }
    }

    report.semantic_match = sem_ok;
    report.ok = report.rgba_match && report.semantic_match;
    if (!report.rgba_match && report.mismatch_detail.empty()) {
        report.mismatch_detail = "rgba_pixel_sha256_mismatch";
    }
    cold_session.shutdown();
    return report;
}

std::vector<LiveControlStateSnapshot> CdpIncrementalRefreshRouter::live_controls_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return live_controls_;
}

CdpDomainHandlerResult CdpIncrementalRefreshRouter::handle_kovadev_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.getIncrementalRefreshPolicy") {
        std::string out = "{";
        out += "\"selectedDefaultStrategy\":\"keyed_incremental_patch\"";
        out += ",\"fallbackStrategy\":\"clean_reset_rebuild\"";
        out += ",\"defaultLoaderMechanism\":\"conservative_module_reload\"";
        out += ",\"verifiedFunctionPatchEnabled\":" +
               std::string(allow_verified_function_patch_ ? "true" : "false");
        out += ",\"claimsSubMsCompileToFrame\":false";
        out += ",\"matchingKey\":\"(stable_key,widget_type,schema_version)\"";
        out += "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    if (ctx.method == "KovaDev.getHotRefreshResourceLedger") {
        return {.handled = true,
                .ok = true,
                .result_json = format_ledger_json(resource_ledger_snapshot())};
    }

    if (ctx.method == "KovaDev.advanceRefreshGpuFence") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        const uint64_t fence = static_cast<uint64_t>(
            std::max<int64_t>(0, ctx.params.at("completedFence").number<int64_t>().value_or(0)));
        const uint32_t freed = advance_gpu_fence(fence);
        const auto snap = resource_ledger_snapshot();
        return {.handled = true,
                .ok = true,
                .result_json = "{\"ok\":true,\"reclaimedNow\":" + std::to_string(freed) +
                               ",\"ledger\":" + format_ledger_json(snap) + "}"};
    }

    if (ctx.method == "KovaDev.setControlImePreedit") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        const std::string key = ctx.params.at("stableKey").text();
        if (key.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: stableKey required"};
        }
        const bool composing =
            !ctx.params.at("composing").is_bool() || ctx.params.at("composing").flag();
        const std::string preedit = ctx.params.at("preeditText").text();
        const uint32_t cs = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("caretStart").number<int64_t>().value_or(0)));
        const uint32_t ce = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("caretEnd").number<int64_t>().value_or(0)));
        if (!set_control_ime_preedit(ctx.target_id, key, composing, preedit, cs, ce)) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "CONTROL_NOT_FOUND_OR_STALE_TARGET: " + key};
        }
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }

    if (ctx.method == "KovaDev.setControlTransientState") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        const std::string key = ctx.params.at("stableKey").text();
        if (key.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: stableKey required"};
        }
        std::optional<std::string> text_val;
        if (ctx.params.at("textValue").is_string()) text_val = ctx.params.at("textValue").text();
        std::optional<uint32_t> sel_s;
        if (auto n = ctx.params.at("selectionStart").number<int64_t>()) {
            sel_s = static_cast<uint32_t>(std::max<int64_t>(0, *n));
        }
        std::optional<uint32_t> sel_e;
        if (auto n = ctx.params.at("selectionEnd").number<int64_t>()) {
            sel_e = static_cast<uint32_t>(std::max<int64_t>(0, *n));
        }
        std::optional<float> sc_y;
        if (auto n = ctx.params.at("scrollY").number<double>()) {
            sc_y = static_cast<float>(*n);
        }
        const bool ok = set_control_transient_state(
            ctx.target_id, ctx.cdp_session_id, key, text_val, sel_s, sel_e, sc_y);
        if (!ok) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "CONTROL_NOT_FOUND_OR_STALE_TARGET: " + key};
        }
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }

    if (ctx.method == "KovaDev.applyIncrementalRefresh") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        RefreshBatchSpec spec;
        spec.source_revision = ctx.params.at("sourceRevision").text();
        spec.build_identity = ctx.params.at("buildIdentity").text();
        if (spec.build_identity.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: buildIdentity required"};
        }
        spec.edit_category = parse_edit_category(ctx.params.at("editCategory").text("copy"));
        spec.requested_loader = parse_loader_mechanism(
            ctx.params.at("requestedLoader").text("conservative_module_reload"));
        spec.state_schema_version = static_cast<uint64_t>(
            ctx.params.at("stateSchemaVersion").number<int64_t>().value_or(
                static_cast<int64_t>(active_state_schema_version_)));
        spec.initializer_fingerprint = static_cast<uint64_t>(
            ctx.params.at("initializerFingerprint").number<int64_t>().value_or(
                static_cast<int64_t>(active_initializer_fingerprint_)));
        spec.abi_compatible =
            !ctx.params.at("abiCompatible").is_bool() || ctx.params.at("abiCompatible").flag();
        spec.explicit_clean_reset = ctx.params.at("explicitCleanReset").flag();
        spec.is_checkpoint =
            !ctx.params.at("isCheckpoint").is_bool() || ctx.params.at("isCheckpoint").flag();
        spec.prepended_banner_text = ctx.params.at("prependedBannerText").text();

        if (ctx.params.at("controls").is_array()) {
            for (const auto item : ctx.params.at("controls").items()) {
                RefreshControlSpec c;
                c.identity.stable_key = item.at("stableKey").text();
                c.identity.widget_type = item.at("widgetType").text("View");
                c.identity.schema_version = static_cast<uint32_t>(
                    std::max<int64_t>(1, item.at("schemaVersion").number<int64_t>().value_or(1)));
                c.child_index = static_cast<uint32_t>(
                    std::max<int64_t>(0, item.at("childIndex").number<int64_t>().value_or(0)));
                c.source_line = static_cast<uint32_t>(
                    std::max<int64_t>(0, item.at("sourceLine").number<int64_t>().value_or(0)));
                c.label_or_initial_text = item.at("labelOrInitialText").text();
                c.width = static_cast<float>(item.at("width").number<double>().value_or(180.0));
                c.derived_key = item.at("derivedKey").text();
                c.derived_fn_fingerprint = static_cast<uint64_t>(
                    std::max<int64_t>(0, item.at("derivedFnFingerprint").number<int64_t>().value_or(0)));
                c.derived_prefix = item.at("derivedPrefix").text();
                spec.controls.push_back(std::move(c));
            }
        }

        const auto receipt = apply_refresh(spec, ctx.target_id, ctx.cdp_session_id);
        return {.handled = true, .ok = true, .result_json = format_receipt_json(receipt)};
    }

    return {.handled = false};
}

void install_cdp_incremental_refresh_handlers(
    CdpRouter& router,
    CdpIncrementalRefreshRouter& refresh_router,
    DevSession::AdapterFactory clean_adapter_factory) {
    router.register_domain_handler(
        "KovaDev",
        [&refresh_router, factory = std::move(clean_adapter_factory)](
            DevSession& s, const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            if (ctx.method == "KovaDev.verifyCleanStartParity") {
                const auto rep = refresh_router.verify_clean_start_parity(
                    ctx.target_id, ctx.cdp_session_id, factory);
                std::string out = "{";
                out += "\"ok\":" + std::string(rep.ok ? "true" : "false");
                out += ",\"rgbaMatch\":" + std::string(rep.rgba_match ? "true" : "false");
                out += ",\"semanticMatch\":" + std::string(rep.semantic_match ? "true" : "false");
                out += ",\"incrementalRgbaSha256\":" + json_quote(rep.incremental_rgba_sha256);
                out += ",\"coldStartRgbaSha256\":" + json_quote(rep.cold_start_rgba_sha256);
                out += ",\"mismatchDetail\":" + json_quote(rep.mismatch_detail);
                out += "}";
                return {.handled = true, .ok = true, .result_json = std::move(out)};
            }
            return refresh_router.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
