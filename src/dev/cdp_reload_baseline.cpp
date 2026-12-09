#include "kova/dev/cdp_dom_ax.hpp"
#include "kova/dev/cdp_reload_baseline.hpp"

#include <cstdio>
#include <filesystem>
#include <sstream>
#include <utility>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrMethodNotSupported = -32601;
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

std::string encode_fixture_payload(const DevSceneFixtureSpec& fx) {
    std::ostringstream oss;
    oss << fx.fixture_id << "\n"
        << fx.entry_route << "\n"
        << fx.initial_button_clicks << "\n"
        << fx.initial_scroll_y << "\n"
        << (fx.initial_popup_open ? "1" : "0") << "\n"
        << fx.initial_input_text;
    return oss.str();
}

std::string format_outcome_json(const DevReloadOutcome& o) {
    std::string out = "{";
    out += "\"ok\":" + std::string(o.ok ? "true" : "false");
    out += ",\"strategy\":" + json_quote(o.strategy);
    out += ",\"diagnostic\":" + json_quote(o.diagnostic);
    out += ",\"stateReset\":" + std::string(o.state_reset ? "true" : "false");
    out += ",\"fellBackToLkg\":" + std::string(o.fell_back_to_lkg ? "true" : "false");
    out += ",\"imeEphemeralPreserved\":false";
    out += ",\"sideEffectsRolledBack\":false";
    out += ",\"applicationRunId\":" + json_quote(o.active_run_id);
    out += ",\"sourceRevision\":" + json_quote(o.active_source_revision);
    out += ",\"buildIdentity\":" + json_quote(o.active_build_identity);
    out += ",\"codeEpoch\":" + std::to_string(o.code_epoch);
    out += ",\"stateRevision\":" + std::to_string(o.state_revision);
    out += ",\"frameId\":" + std::to_string(o.frame_id);
    out += ",\"fixtureId\":" + json_quote(o.active_fixture_id);
    out += "}";
    return out;
}

} // namespace

DevReloadBaselineManager::DevReloadBaselineManager(DevSession& session, CdpRouter& router)
    : session_(session), router_(router) {
    DevSceneFixtureSpec def;
    def.fixture_id = "default_main";
    def.worktree_id = session_.worktree_id();
    def.entry_route = "/main";
    def.initial_button_clicks = 0;
    def.initial_input_text = "initial";
    def.initial_scroll_y = 0.0f;
    def.initial_popup_open = false;
    fixtures_.emplace(def.fixture_id, std::move(def));
    capture_lkg_if_valid_locked();
}

void DevReloadBaselineManager::capture_lkg_if_valid_locked() {
    if (const auto* proc = session_.active_process()) {
        if (proc->state() == DevHostLifecycleState::Ready) {
            lkg_config_ = proc->config();
        }
    }
}

bool DevReloadBaselineManager::register_fixture(DevSceneFixtureSpec fixture,
                                                std::string* error_out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (fixture.fixture_id.empty()) {
        if (error_out) *error_out = "INVALID_FIXTURE: fixture_id required";
        return false;
    }
    if (fixture.worktree_id.empty()) {
        fixture.worktree_id = session_.worktree_id();
    }
    if (fixture.worktree_id != session_.worktree_id()) {
        if (error_out) {
            *error_out = "CROSS_WORKTREE_FIXTURE_FORBIDDEN: fixture worktree_id does not match session";
        }
        return false;
    }
    fixtures_[fixture.fixture_id] = std::move(fixture);
    return true;
}

std::optional<DevSceneFixtureSpec> DevReloadBaselineManager::find_fixture(
    std::string_view fixture_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = fixtures_.find(std::string(fixture_id));
    if (it == fixtures_.end()) return std::nullopt;
    return it->second;
}

DevReloadOutcome DevReloadBaselineManager::apply_fixture_locked(
    DevHostProcess& proc,
    std::string_view target_id,
    const DevSceneFixtureSpec& fx,
    std::string strategy_label) {
    capture_lkg_if_valid_locked();
    HostMessageEnvelope env{
        .application_run_id = proc.config().application_run_id,
        .target_id = std::string(target_id),
        .process_generation = proc.process_generation(),
        .method = "scene.apply_fixture",
        .payload = encode_fixture_payload(fx),
    };
    const auto res = session_.dispatch(env);
    if (!res.ok) {
        DevReloadOutcome fail{
            .ok = false,
            .cdp_error_code = res.cdp_error_code,
            .error_code = res.error_code,
            .strategy = std::move(strategy_label),
            .diagnostic = res.message,
            .state_reset = false,
            .active_run_id = proc.config().application_run_id,
            .active_source_revision = proc.config().source_revision,
            .active_build_identity = proc.config().build_identity,
            .code_epoch = proc.code_epoch(),
            .state_revision = proc.state_revision(),
            .frame_id = proc.frame_id(),
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = fail;
        return fail;
    }
    active_fixture_id_ = fx.fixture_id;
    DevReloadOutcome ok{
        .ok = true,
        .cdp_error_code = 0,
        .strategy = std::move(strategy_label),
        .diagnostic = "scene reset to controlled fixture baseline",
        .state_reset = true,
        .fell_back_to_lkg = false,
        .ime_ephemeral_preserved = false,
        .side_effects_rolled_back = false,
        .active_run_id = proc.config().application_run_id,
        .active_source_revision = proc.config().source_revision,
        .active_build_identity = proc.config().build_identity,
        .code_epoch = proc.code_epoch(),
        .state_revision = proc.state_revision(),
        .frame_id = proc.frame_id(),
        .active_fixture_id = active_fixture_id_,
    };
    last_outcome_ = ok;
    return ok;
}

DevReloadOutcome DevReloadBaselineManager::enter_fixture(std::string_view target_id,
                                                         std::string_view fixture_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.ok = false,
                .cdp_error_code = kCdpErrStaleTargetOrSession,
                .error_code = "STALE_TARGET_OR_SESSION",
                .diagnostic = "no active dev host process"};
    }
    auto it = fixtures_.find(std::string(fixture_id));
    if (it == fixtures_.end()) {
        return {.ok = false,
                .cdp_error_code = kCdpErrInvalidRequest,
                .error_code = "UNKNOWN_FIXTURE",
                .diagnostic = "fixture not registered in current worktree"};
    }
    if (it->second.worktree_id != session_.worktree_id()) {
        return {.ok = false,
                .cdp_error_code = kCdpErrCapabilityUnsupported,
                .error_code = "CROSS_WORKTREE_FIXTURE_FORBIDDEN",
                .diagnostic = "cannot enter fixture owned by another worktree"};
    }
    return apply_fixture_locked(*proc, target_id, it->second, "enter_fixture_reset");
}

DevReloadOutcome DevReloadBaselineManager::page_reload(std::string_view target_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.ok = false,
                .cdp_error_code = kCdpErrStaleTargetOrSession,
                .error_code = "STALE_TARGET_OR_SESSION",
                .diagnostic = "no active dev host process"};
    }
    const auto& fx = fixtures_.at(active_fixture_id_);
    return apply_fixture_locked(*proc, target_id, fx, "page_reload_reset");
}

DevReloadOutcome DevReloadBaselineManager::apply_update(
    const DevArtifactUpdateSpec& update,
    std::vector<CdpOutboundEvent>* out_events) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready) {
        return {.ok = false,
                .cdp_error_code = kCdpErrStaleTargetOrSession,
                .error_code = "STALE_TARGET_OR_SESSION",
                .diagnostic = "no active dev host process"};
    }
    capture_lkg_if_valid_locked();

    // 1. Cross-worktree protection
    if (!update.worktree_id.empty() && update.worktree_id != session_.worktree_id()) {
        DevReloadOutcome rej{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "CROSS_WORKTREE_ARTIFACT_FORBIDDEN",
            .strategy = "rejected_keep_current",
            .diagnostic = "artifact worktree_id mismatch; keeping active build intact",
            .state_reset = false,
            .active_run_id = proc->config().application_run_id,
            .active_source_revision = proc->config().source_revision,
            .active_build_identity = proc->config().build_identity,
            .code_epoch = proc->code_epoch(),
            .state_revision = proc->state_revision(),
            .frame_id = proc->frame_id(),
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = rej;
        return rej;
    }

    // 2. Compile / verification failure MUST NOT corrupt the currently running version!
    if (!update.compile_verified) {
        DevReloadOutcome rej{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "COMPILE_OR_VERIFY_FAILED",
            .strategy = "rejected_keep_current",
            .diagnostic = "candidate failed compilation/verification; current running build preserved",
            .state_reset = false,
            .active_run_id = proc->config().application_run_id,
            .active_source_revision = proc->config().source_revision,
            .active_build_identity = proc->config().build_identity,
            .code_epoch = proc->code_epoch(),
            .state_revision = proc->state_revision(),
            .frame_id = proc->frame_id(),
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = rej;
        return rej;
    }

    // 3. Incompatible state update without explicit reset permission -> refuse rather than silently losing state!
    if (!update.state_schema_compatible && !update.allow_reset_fallback) {
        DevReloadOutcome rej{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "STATE_RESET_REQUIRED",
            .strategy = "rejected_keep_current",
            .diagnostic = "state schema incompatible; pass allowResetFallback=true or call cleanRestart",
            .state_reset = false,
            .active_run_id = proc->config().application_run_id,
            .active_source_revision = proc->config().source_revision,
            .active_build_identity = proc->config().build_identity,
            .code_epoch = proc->code_epoch(),
            .state_revision = proc->state_revision(),
            .frame_id = proc->frame_id(),
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = rej;
        return rej;
    }

    // 4. Compatible in-place dev refresh preserving current UI state!
    if (update.state_schema_compatible && !update.simulate_startup_failure) {
        proc->apply_in_place_code_epoch(update.source_revision, update.build_identity,
                                        update.resource_path);
        capture_lkg_if_valid_locked();
        DevReloadOutcome ok{
            .ok = true,
            .cdp_error_code = 0,
            .strategy = "preserve_state_refresh",
            .diagnostic = "applied compatible build epoch while preserving business state",
            .state_reset = false,
            .fell_back_to_lkg = false,
            .ime_ephemeral_preserved = false,
            .side_effects_rolled_back = false,
            .active_run_id = proc->config().application_run_id,
            .active_source_revision = proc->config().source_revision,
            .active_build_identity = proc->config().build_identity,
            .code_epoch = proc->code_epoch(),
            .state_revision = proc->state_revision(),
            .frame_id = proc->frame_id(),
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = ok;
        return ok;
    }

    // 5. Fallback to clean restart when incompatible + allow_reset_fallback (or startup test).
    mutex_.unlock();
    auto res = clean_restart(update, active_fixture_id_, out_events);
    mutex_.lock();
    return res;
}

DevReloadOutcome DevReloadBaselineManager::clean_restart(
    const DevArtifactUpdateSpec& spec,
    std::string_view fixture_id,
    std::vector<CdpOutboundEvent>* out_events) {
    std::lock_guard<std::mutex> lock(mutex_);
    capture_lkg_if_valid_locked();

    if (!spec.worktree_id.empty() && spec.worktree_id != session_.worktree_id()) {
        DevReloadOutcome rej{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "CROSS_WORKTREE_ARTIFACT_FORBIDDEN",
            .strategy = "rejected_keep_current",
            .diagnostic = "cannot restart into artifact from another worktree",
            .state_reset = false,
        };
        last_outcome_ = rej;
        return rej;
    }
    if (!spec.compile_verified) {
        const auto* cur = session_.active_process();
        DevReloadOutcome rej{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "COMPILE_OR_VERIFY_FAILED",
            .strategy = "rejected_keep_current",
            .diagnostic = "refusing clean restart into unverified artifact",
            .state_reset = false,
            .active_run_id = cur ? cur->config().application_run_id : "",
            .active_source_revision = cur ? cur->config().source_revision : "",
            .active_build_identity = cur ? cur->config().build_identity : "",
            .code_epoch = cur ? cur->code_epoch() : 0,
            .state_revision = cur ? cur->state_revision() : 0,
            .frame_id = cur ? cur->frame_id() : 0,
            .active_fixture_id = active_fixture_id_,
        };
        last_outcome_ = rej;
        return rej;
    }

    const std::string target_fx_id =
        fixture_id.empty() ? active_fixture_id_ : std::string(fixture_id);
    if (!fixtures_.contains(target_fx_id)) {
        return {.ok = false,
                .cdp_error_code = kCdpErrInvalidRequest,
                .error_code = "UNKNOWN_FIXTURE",
                .diagnostic = "requested restart fixture does not exist"};
    }

    DevHostLaunchConfig base_cfg =
        lkg_config_.value_or(session_.active_process() ? session_.active_process()->config()
                                                       : DevHostLaunchConfig{});
    DevHostLaunchConfig next_cfg = base_cfg;
    next_cfg.application_run_id =
        spec.application_run_id.empty()
            ? ("run_restart_g" + std::to_string(session_.current_generation() + 1) + "_0001")
            : spec.application_run_id;
    if (!spec.source_revision.empty()) next_cfg.source_revision = spec.source_revision;
    if (!spec.build_identity.empty()) next_cfg.build_identity = spec.build_identity;
    if (!spec.resource_path.empty()) next_cfg.resource_path = spec.resource_path;

    // Simulate / detect startup failure -> recover automatically from Last-Known-Good (LKG)!
    if (spec.simulate_startup_failure) {
        if (!lkg_config_.has_value()) {
            return {.ok = false,
                    .cdp_error_code = kCdpErrCapabilityUnsupported,
                    .error_code = "STARTUP_FAILED_NO_LKG",
                    .strategy = "startup_failed_no_lkg",
                    .diagnostic = "candidate failed on startup and no LKG artifact was recorded",
                    .state_reset = true};
        }
        DevHostLaunchConfig recovery_cfg = *lkg_config_;
        recovery_cfg.application_run_id =
            "run_lkg_recover_g" + std::to_string(session_.current_generation() + 1) + "_0001";
        std::string rerr;
        const bool recovered = router_.restart_process(recovery_cfg, out_events, &rerr);
        auto* rproc = session_.active_process();
        if (recovered && rproc && !rproc->live_windows().empty()) {
            const auto main_tid = rproc->live_windows().front().target_id;
            (void)apply_fixture_locked(*rproc, main_tid, fixtures_.at(target_fx_id),
                                       "fallback_to_lkg");
        }
        DevReloadOutcome lkg_out{
            .ok = false,
            .cdp_error_code = kCdpErrCapabilityUnsupported,
            .error_code = "STARTUP_FAILED_RECOVERED_LKG",
            .strategy = "fallback_to_lkg",
            .diagnostic = "candidate crashed/failed at startup; automatically restarted LKG build (" +
                          recovery_cfg.build_identity + ") with stateReset=true",
            .state_reset = true,
            .fell_back_to_lkg = recovered,
            .ime_ephemeral_preserved = false,
            .side_effects_rolled_back = false,
            .active_run_id = rproc ? rproc->config().application_run_id : "",
            .active_source_revision = rproc ? rproc->config().source_revision : "",
            .active_build_identity = rproc ? rproc->config().build_identity : "",
            .code_epoch = rproc ? rproc->code_epoch() : 0,
            .state_revision = rproc ? rproc->state_revision() : 0,
            .frame_id = rproc ? rproc->frame_id() : 0,
            .active_fixture_id = target_fx_id,
        };
        last_outcome_ = lkg_out;
        return lkg_out;
    }

    std::string rerr;
    if (!router_.restart_process(next_cfg, out_events, &rerr)) {
        return {.ok = false,
                .cdp_error_code = kCdpErrCapabilityUnsupported,
                .error_code = "RESTART_FAILED",
                .strategy = "restart_failed",
                .diagnostic = rerr,
                .state_reset = true};
    }

    auto* new_proc = session_.active_process();
    const std::string new_main_tid = new_proc->live_windows().front().target_id;
    (void)apply_fixture_locked(*new_proc, new_main_tid, fixtures_.at(target_fx_id),
                               "clean_restart_reset");
    capture_lkg_if_valid_locked();

    DevReloadOutcome ok{
        .ok = true,
        .cdp_error_code = 0,
        .strategy = "clean_restart_reset",
        .diagnostic = "clean process restart completed and entered controlled fixture",
        .state_reset = true,
        .fell_back_to_lkg = false,
        .ime_ephemeral_preserved = false,
        .side_effects_rolled_back = false,
        .active_run_id = new_proc->config().application_run_id,
        .active_source_revision = new_proc->config().source_revision,
        .active_build_identity = new_proc->config().build_identity,
        .code_epoch = new_proc->code_epoch(),
        .state_revision = new_proc->state_revision(),
        .frame_id = new_proc->frame_id(),
        .active_fixture_id = active_fixture_id_,
    };
    last_outcome_ = ok;
    return ok;
}

DevReloadOutcome DevReloadBaselineManager::last_outcome() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_outcome_;
}

void install_cdp_reload_baseline_handlers(CdpRouter& router, DevReloadBaselineManager& manager) {
    // --- Standard CDP Page domain: Page.reload (standard empty {} response; never Page.navigate) ---
    router.register_domain_handler(
        "Page",
        [&manager](DevSession&, const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            if (ctx.method == "Page.reload") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message =
                                "OBSERVER_READ_ONLY: observer session cannot execute Page.reload"};
                }
                const auto out = manager.page_reload(ctx.target_id);
                if (!out.ok) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = out.cdp_error_code,
                            .error_message = out.error_code + ": " + out.diagnostic};
                }
                // Standard CDP Page.reload returns `{}` without non-standard fields!
                return {.handled = true, .ok = true, .result_json = "{}"};
            }
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrMethodNotSupported,
                    .error_message = "METHOD_NOT_SUPPORTED: " + ctx.method};
        });

    // --- KovaDev extension methods for fixture entry, state-preserving refresh, and LKG diagnostics ---
    // Note: also delegates KovaDev.getNodeProvenance by re-invoking DOM/AX provenance logic when needed.
    install_cdp_dom_ax_handlers(router);
    router.register_domain_handler(
        "KovaDev",
        [&manager](DevSession& session,
                   const CdpDomainDispatchContext& ctx) -> CdpDomainHandlerResult {
            if (ctx.method == "KovaDev.registerFixture") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = "OBSERVER_READ_ONLY"};
                }
                DevSceneFixtureSpec fx;
                fx.fixture_id = ctx.params.at("fixtureId").text();
                fx.worktree_id = ctx.params.at("worktreeId").text();
                fx.entry_route = ctx.params.at("entryRoute").text("/main");
                fx.initial_button_clicks =
                    ctx.params.at("initialClicks").number<uint64_t>().value_or(0);
                fx.initial_input_text = ctx.params.at("initialInputText").text("initial");
                fx.initial_scroll_y =
                    ctx.params.at("initialScrollY").number<float>().value_or(0.0f);
                fx.initial_popup_open = ctx.params.at("initialPopupOpen").flag();
                std::string ferr;
                if (!manager.register_fixture(std::move(fx), &ferr)) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = ferr};
                }
                return {.handled = true, .ok = true, .result_json = "{\"registered\":true}"};
            }

            if (ctx.method == "KovaDev.enterFixture") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = "OBSERVER_READ_ONLY"};
                }
                const auto out =
                    manager.enter_fixture(ctx.target_id, ctx.params.at("fixtureId").text());
                if (!out.ok) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = out.cdp_error_code,
                            .error_message = out.error_code + ": " + out.diagnostic};
                }
                return {.handled = true, .ok = true, .result_json = format_outcome_json(out)};
            }

            if (ctx.method == "KovaDev.refreshPreserveState") {
                if (ctx.session_role != "controller") {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrCapabilityUnsupported,
                            .error_message = "OBSERVER_READ_ONLY"};
                }
                DevArtifactUpdateSpec spec;
                spec.worktree_id = ctx.params.at("worktreeId").text();
                spec.source_revision = ctx.params.at("sourceRevision").text();
                spec.build_identity = ctx.params.at("buildIdentity").text();
                spec.resource_path = ctx.params.at("resourcePath").text();
                spec.compile_verified =
                    !ctx.params.at("compileVerified").is_bool() ||
                    ctx.params.at("compileVerified").flag();
                spec.state_schema_compatible =
                    !ctx.params.at("stateSchemaCompatible").is_bool() ||
                    ctx.params.at("stateSchemaCompatible").flag();
                spec.allow_reset_fallback = ctx.params.at("allowResetFallback").flag();
                spec.simulate_startup_failure = ctx.params.at("simulateStartupFailure").flag();
                const auto out = manager.apply_update(spec, nullptr);
                if (!out.ok) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = out.cdp_error_code,
                            .error_message = out.error_code + ": " + out.diagnostic};
                }
                return {.handled = true, .ok = true, .result_json = format_outcome_json(out)};
            }

            if (ctx.method == "KovaDev.getLastReloadOutcome") {
                return {.handled = true,
                        .ok = true,
                        .result_json = format_outcome_json(manager.last_outcome())};
            }

            if (ctx.method == "KovaDev.getNodeProvenance") {
                auto* proc = session.active_process();
                if (!proc) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrStaleTargetOrSession,
                            .error_message = "STALE_TARGET_OR_SESSION: no active process"};
                }
                const int64_t query_id =
                    ctx.params.at("backendNodeId").number<int64_t>().value_or(0);
                if (query_id <= 0) {
                    return {.handled = true,
                            .ok = false,
                            .error_code = kCdpErrInvalidRequest,
                            .error_message = "INVALID_REQUEST: integer backendNodeId required"};
                }
                const auto nodes = proc->inspect_scene_nodes(ctx.target_id);
                for (const auto& n : nodes) {
                    if (n.backend_node_id == query_id) {
                        const auto& prov = n.provenance;
                        std::string res = "{";
                        res += "\"node_id\":" + json_quote("node_" + std::to_string(n.backend_node_id));
                        res += ",\"backend_node_id\":" + std::to_string(n.backend_node_id);
                        res += ",\"template_id\":" + json_quote(n.template_id);
                        res += ",\"instance_id\":" + json_quote(n.instance_id);
                        res += ",\"native_peer_id\":" + json_quote(n.native_peer_id);
                        res += ",\"worktree_id\":" + json_quote(proc->config().worktree_id);
                        res += ",\"worktree_root\":" + json_quote(proc->config().worktree_root);
                        res += ",\"source_revision\":" +
                               json_quote(prov.build_source_revision.empty()
                                              ? proc->config().source_revision
                                              : prov.build_source_revision);
                        res += ",\"build_identity\":" +
                               json_quote(prov.build_identity.empty()
                                              ? proc->config().build_identity
                                              : prov.build_identity);
                        if (!prov.resolved || prov.relative_file.empty()) {
                            res += ",\"status\":\"missing\",\"file\":null,\"line\":null,\"column\":null";
                        } else {
                            const auto mapped =
                                (std::filesystem::path(proc->config().worktree_root) /
                                 prov.relative_file)
                                    .lexically_normal()
                                    .string();
                            res += ",\"status\":\"resolved\"";
                            res += ",\"file\":" + json_quote(mapped);
                            res += ",\"line\":" + std::to_string(prov.line > 0 ? prov.line : 1);
                            res += ",\"column\":" + std::to_string(prov.column > 0 ? prov.column : 1);
                            res += ",\"frozen_source_snippet\":" + json_quote(prov.frozen_snippet);
                        }
                        res += "}";
                        return {.handled = true, .ok = true, .result_json = std::move(res)};
                    }
                }
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrStaleTargetOrSession,
                        .error_message = "STALE_TARGET_OR_SESSION: stale backendNodeId"};
            }

            return {.handled = false};
        });
}

} // namespace kova::dev
