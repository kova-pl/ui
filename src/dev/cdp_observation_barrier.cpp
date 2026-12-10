#include "kova/dev/cdp_observation_barrier.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrStaleTargetOrSession = -32002;
constexpr int kCdpErrFrameBarrierTimeout = -32007;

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

// Builds a strict `kova.ui.observation_envelope.v1` JSON document matching
// contracts/cdp-dev-session/schemas/observation-envelope.v1.schema.json (additionalProperties: false).
std::string build_observation_envelope_json(
    const DevHostProcess& proc,
    const BarrierMilestoneRecord& rec,
    std::string_view code_applied_outcome,
    std::string_view frame_ready_outcome) {
    const auto nodes = proc.inspect_scene_nodes(rec.target_id);
    std::string env = "{";
    env += "\"schema\":\"kova.ui.observation_envelope.v1\"";
    env += ",\"worktree_id\":" + json_quote(rec.worktree_id);
    env += ",\"application_run_id\":" + json_quote(rec.application_run_id);
    env += ",\"source_revision\":" + json_quote(rec.source_revision);
    env += ",\"build_identity\":" + json_quote(rec.build_identity);
    env += ",\"code_epoch\":" + std::to_string(rec.code_epoch);
    env += ",\"state_revision\":" + std::to_string(rec.state_revision);
    env += ",\"frame_id\":" + std::to_string(rec.frame_id);
    env += ",\"target_id\":" + json_quote(rec.target_id);
    env += ",\"cdp_session_id\":" + json_quote(rec.cdp_session_id);
    env += ",\"coherence_mode\":" + json_quote(rec.coherence_mode);
    env += ",\"outcomes\":{";
    env += "\"code_applied\":" + json_quote(code_applied_outcome);
    env += ",\"frame_capture_ready\":" + json_quote(frame_ready_outcome);
    env += ",\"action_delivered\":\"none\"";
    env += ",\"business_outcome\":\"not_checked\"";
    env += "}";
    env += ",\"provenance\":[";
    for (size_t i = 0; i < nodes.size(); ++i) {
        if (i > 0) env += ",";
        const auto& n = nodes[i];
        env += "{\"node_id\":" + json_quote("node_" + std::to_string(n.backend_node_id));
        env += ",\"template_id\":" + json_quote(n.template_id);
        env += ",\"instance_id\":" + json_quote(n.instance_id);
        if (n.provenance.resolved && !n.provenance.relative_file.empty()) {
            const auto mapped = (std::filesystem::path(proc.config().worktree_root) /
                                 n.provenance.relative_file)
                                    .lexically_normal()
                                    .string();
            env += ",\"status\":\"resolved\"";
            env += ",\"file\":" + json_quote(mapped);
            env += ",\"line\":" + std::to_string(std::max<uint32_t>(1u, n.provenance.line));
            env += ",\"column\":" + std::to_string(std::max<uint32_t>(1u, n.provenance.column));
        } else {
            env += ",\"status\":\"missing\",\"file\":null,\"line\":null,\"column\":null";
        }
        env += "}";
    }
    env += "]}";
    return env;
}

std::string format_barrier_record_json(const BarrierMilestoneRecord& r) {
    std::string out = "{";
    out += "\"stage\":" + json_quote(r.stage);
    out += ",\"status\":" + json_quote(r.status);
    out += ",\"is_checkpoint\":" + std::string(r.is_checkpoint ? "true" : "false");
    out += ",\"continuous_animation\":" + std::string(r.continuous_animation ? "true" : "false");
    out += ",\"coherence_retries\":" + std::to_string(r.coherence_retries);
    out += ",\"coherence_mode\":" + json_quote(r.coherence_mode);
    out += ",\"build_identity\":" + json_quote(r.build_identity);
    out += ",\"source_revision\":" + json_quote(r.source_revision);
    out += ",\"code_epoch\":" + std::to_string(r.code_epoch);
    out += ",\"state_revision\":" + std::to_string(r.state_revision);
    out += ",\"frame_id\":" + std::to_string(r.frame_id);
    out += ",\"content_sha256\":" + json_quote(r.content_sha256);
    if (!r.observation_envelope_json.empty()) {
        out += ",\"envelope\":" + r.observation_envelope_json;
    } else {
        out += ",\"envelope\":null";
    }
    out += "}";
    return out;
}

} // namespace

CdpObservationBarrierManager::CdpObservationBarrierManager(DevSession& session,
                                                           CdpNativeCaptureManager& capture,
                                                           size_t max_ring_size)
    : session_(session),
      capture_(capture),
      max_ring_size_(std::max<size_t>(2u, max_ring_size)) {}

void CdpObservationBarrierManager::push_ring_locked(BarrierMilestoneRecord rec) {
    while (ring_.size() >= max_ring_size_) {
        ring_.pop_front();
    }
    ring_.push_back(std::move(rec));
}

std::vector<BarrierMilestoneRecord> CdpObservationBarrierManager::history_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::vector<BarrierMilestoneRecord>(ring_.begin(), ring_.end());
}

BarrierMilestoneRecord CdpObservationBarrierManager::materialize_committed_milestone_locked(
    DevHostProcess& proc,
    const PendingBuildBatch& batch,
    std::string_view target_id,
    std::string_view cdp_session_id,
    uint32_t max_coherence_retries,
    uint32_t simulated_desync_attempts) {
    proc.apply_in_place_code_epoch(batch.source_revision, batch.build_identity,
                                   batch.resource_path);

    BarrierMilestoneRecord rec;
    rec.is_checkpoint = batch.is_checkpoint;
    rec.continuous_animation = batch.continuous_animation;
    rec.worktree_id = proc.config().worktree_id;
    rec.application_run_id = proc.config().application_run_id;
    rec.source_revision = proc.config().source_revision;
    rec.build_identity = proc.config().build_identity;
    rec.target_id = std::string(target_id);
    rec.cdp_session_id = std::string(cdp_session_id);

    // Bounded coherence verification loop: ensures Image + DOM/AX snapshots agree on
    // (application_run_id, build_identity, code_epoch, state_revision).
    // Continuous animations unblock immediately after this first coherent frame commits!
    bool coherent = false;
    NativeCaptureFrame cap;
    for (uint32_t attempt = 0; attempt <= max_coherence_retries; ++attempt) {
        cap = capture_.capture_target_frame(proc, target_id, cdp_session_id);
        const uint64_t dom_epoch = proc.code_epoch();
        const uint64_t dom_srev = proc.state_revision();
        const bool simulated_mismatch = (attempt < simulated_desync_attempts);

        if (cap.ok && !simulated_mismatch && cap.code_epoch == dom_epoch &&
            cap.state_revision == dom_srev && cap.build_identity == proc.config().build_identity) {
            coherent = true;
            rec.coherence_retries = attempt;
            rec.coherence_mode = (attempt == 0) ? "atomic" : "non_atomic_verified";
            break;
        }
        rec.coherence_retries = attempt + 1u;
    }

    rec.code_epoch = proc.code_epoch();
    rec.state_revision = proc.state_revision();
    rec.frame_id = cap.ok ? cap.frame_id : proc.frame_id();
    rec.content_sha256 = cap.png_sha256;

    if (!coherent) {
        rec.stage = "frame_ready";
        rec.status = "coherence_failed";
        rec.coherence_mode = "non_atomic_verified";
        rec.observation_envelope_json =
            build_observation_envelope_json(proc, rec, "applied", "timeout");
    } else {
        rec.stage = "capture_ready";
        rec.status = "ready";
        rec.observation_envelope_json =
            build_observation_envelope_json(proc, rec, "applied", "ready");
    }
    push_ring_locked(rec);
    return rec;
}

std::vector<BarrierMilestoneRecord> CdpObservationBarrierManager::publish_build_burst(
    const std::vector<PendingBuildBatch>& burst,
    std::string_view target_id,
    std::string_view cdp_session_id,
    uint32_t max_coherence_retries,
    uint32_t simulated_desync_attempts) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<BarrierMilestoneRecord> out;
    auto* proc = session_.active_process();
    if (!proc || proc->state() != DevHostLifecycleState::Ready || burst.empty()) {
        return out;
    }

    for (size_t i = 0; i < burst.size(); ++i) {
        const auto& b = burst[i];
        const bool is_last = (i + 1 == burst.size());
        // Coalesce rapid non-checkpoint intermediate edits as `superseded`;
        // NEVER drop or skip an `is_checkpoint == true` build!
        if (!is_last && !b.is_checkpoint) {
            BarrierMilestoneRecord sup;
            sup.stage = "superseded";
            sup.status = "superseded";
            sup.is_checkpoint = false;
            sup.continuous_animation = b.continuous_animation;
            sup.worktree_id = proc->config().worktree_id;
            sup.application_run_id = proc->config().application_run_id;
            sup.source_revision = b.source_revision;
            sup.build_identity = b.build_identity;
            sup.target_id = std::string(target_id);
            sup.cdp_session_id = std::string(cdp_session_id);
            sup.code_epoch = proc->code_epoch();
            sup.state_revision = proc->state_revision();
            sup.frame_id = proc->frame_id();
            sup.observation_envelope_json =
                build_observation_envelope_json(*proc, sup, "superseded", "pending");
            push_ring_locked(sup);
            out.push_back(std::move(sup));
        } else {
            out.push_back(materialize_committed_milestone_locked(
                *proc, b, target_id, cdp_session_id, max_coherence_retries,
                simulated_desync_attempts));
        }
    }
    return out;
}

CdpDomainHandlerResult CdpObservationBarrierManager::handle_kovadev_command(
    DevSession& session,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.publishBuildBatch") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required to publish build"};
        }
        std::vector<PendingBuildBatch> burst;
        if (ctx.params.at("batches").is_array()) {
            for (const auto item : ctx.params.at("batches").items()) {
                burst.push_back(PendingBuildBatch{
                    .source_revision = item.at("sourceRevision").text(),
                    .build_identity = item.at("buildIdentity").text(),
                    .resource_path = item.at("resourcePath").text(),
                    .is_checkpoint = item.at("isCheckpoint").flag(),
                    .continuous_animation = item.at("continuousAnimation").flag(),
                });
            }
        } else {
            burst.push_back(PendingBuildBatch{
                .source_revision = ctx.params.at("sourceRevision").text(),
                .build_identity = ctx.params.at("buildIdentity").text(),
                .resource_path = ctx.params.at("resourcePath").text(),
                .is_checkpoint = ctx.params.at("isCheckpoint").flag(),
                .continuous_animation = ctx.params.at("continuousAnimation").flag(),
            });
        }
        if (burst.empty() || burst.front().build_identity.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_REQUEST: buildIdentity required"};
        }

        const uint32_t max_retries = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("maxCoherenceRetries").number<int64_t>().value_or(3)));
        const uint32_t sim_desync = static_cast<uint32_t>(
            std::max<int64_t>(0, ctx.params.at("simulateDesyncAttempts").number<int64_t>().value_or(0)));

        const auto records = publish_build_burst(burst, ctx.target_id, ctx.cdp_session_id,
                                                 max_retries, sim_desync);
        if (records.empty()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: no active process"};
        }
        std::string res = "{\"published\":[";
        for (size_t i = 0; i < records.size(); ++i) {
            if (i > 0) res += ",";
            res += format_barrier_record_json(records[i]);
        }
        res += "]}";
        return {.handled = true, .ok = true, .result_json = std::move(res)};
    }

    if (ctx.method == "KovaDev.waitForFrameBarrier") {
        if (ctx.params.at("cancelRequested").flag()) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrFrameBarrierTimeout,
                    .error_message = "FRAME_BARRIER_TIMEOUT: cancelled by caller"};
        }
        const std::string mode = ctx.params.at("mode").text("latest");
        const std::string req_build = ctx.params.at("buildIdentity").text();

        std::lock_guard<std::mutex> lock(mutex_);
        auto* proc = session.active_process();
        if (!proc || proc->state() != DevHostLifecycleState::Ready) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrStaleTargetOrSession,
                    .error_message = "STALE_TARGET_OR_SESSION: no active process"};
        }

        // If ring is empty and caller queries `latest` (or current active build), materialize baseline now!
        if (ring_.empty() &&
            (mode == "latest" || req_build == proc->config().build_identity)) {
            PendingBuildBatch cur{
                .source_revision = proc->config().source_revision,
                .build_identity = proc->config().build_identity,
            };
            const auto cap =
                capture_.capture_target_frame(*proc, ctx.target_id, ctx.cdp_session_id);
            BarrierMilestoneRecord base;
            base.stage = cap.ok ? "capture_ready" : "frame_ready";
            base.status = cap.ok ? "ready" : "coherence_failed";
            base.worktree_id = proc->config().worktree_id;
            base.application_run_id = proc->config().application_run_id;
            base.source_revision = proc->config().source_revision;
            base.build_identity = proc->config().build_identity;
            base.target_id = ctx.target_id;
            base.cdp_session_id = ctx.cdp_session_id;
            base.code_epoch = proc->code_epoch();
            base.state_revision = proc->state_revision();
            base.frame_id = cap.ok ? cap.frame_id : proc->frame_id();
            base.content_sha256 = cap.png_sha256;
            base.observation_envelope_json =
                build_observation_envelope_json(*proc, base, "applied", cap.ok ? "ready" : "failed");
            push_ring_locked(std::move(base));
        }

        if (mode == "exact_build") {
            if (req_build.empty()) {
                return {.handled = true,
                        .ok = false,
                        .error_code = kCdpErrInvalidRequest,
                        .error_message =
                            "INVALID_REQUEST: buildIdentity required for mode=exact_build"};
            }
            // Search latest matching entry for `req_build` — NEVER spoof a newer build C as build B!
            for (auto it = ring_.rbegin(); it != ring_.rend(); ++it) {
                if (it->build_identity == req_build) {
                    if (it->status == "coherence_failed") {
                        return {.handled = true,
                                .ok = false,
                                .error_code = kCdpErrFrameBarrierTimeout,
                                .error_message =
                                    "FRAME_BARRIER_TIMEOUT: coherence verification exhausted"};
                    }
                    return {.handled = true,
                            .ok = true,
                            .result_json = format_barrier_record_json(*it)};
                }
            }
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrFrameBarrierTimeout,
                    .error_message = "FRAME_BARRIER_TIMEOUT: exact_build " + req_build +
                                     " not observed before deadline"};
        }

        // mode == "latest": return newest ready milestone
        for (auto it = ring_.rbegin(); it != ring_.rend(); ++it) {
            if (it->status == "ready") {
                return {.handled = true,
                        .ok = true,
                        .result_json = format_barrier_record_json(*it)};
            }
        }
        return {.handled = true,
                .ok = false,
                .error_code = kCdpErrFrameBarrierTimeout,
                .error_message = "FRAME_BARRIER_TIMEOUT: no ready frame milestone available"};
    }

    if (ctx.method == "KovaDev.getBarrierHistory") {
        const auto hist = history_snapshot();
        std::string out = "{\"maxRingSize\":" + std::to_string(max_ring_size_) + ",\"history\":[";
        for (size_t i = 0; i < hist.size(); ++i) {
            if (i > 0) out += ",";
            out += format_barrier_record_json(hist[i]);
        }
        out += "]}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    return {.handled = false};
}

void install_cdp_observation_barrier_handlers(CdpRouter& router,
                                              CdpObservationBarrierManager& manager) {
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
