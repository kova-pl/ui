#include "kova/dev/cdp_resource_budget.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace kova::dev {

namespace {

constexpr int kCdpErrInvalidRequest = -32600;
constexpr int kCdpErrCapabilityUnsupported = -32001;
constexpr int kCdpErrResourceOverBudget = -32008;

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

CleanupTrigger parse_cleanup_trigger(std::string_view raw) {
    if (raw == "parent_exit") return CleanupTrigger::ParentExit;
    if (raw == "app_crash") return CleanupTrigger::AppCrash;
    if (raw == "lease_expired") return CleanupTrigger::LeaseExpired;
    return CleanupTrigger::ClientDisconnect;
}

std::string format_ledger_json(const RunResourceLedgerSnapshot& s) {
    std::string out = "{";
    out += "\"schema\":\"kova.ui.resource_ledger.v1\"";
    out += ",\"worktreeId\":" + json_quote(s.worktree_id);
    out += ",\"applicationRunId\":" + json_quote(s.application_run_id);
    out += ",\"budgetTicketId\":" + json_quote(s.budget_ticket_id);
    out += ",\"leaseActive\":" + std::string(s.lease_active ? "true" : "false");
    out += ",\"leaseConverged\":" + std::string(s.lease_converged ? "true" : "false");
    out += ",\"businessClockPaused\":false";
    out += ",\"hardArbitraryAppHeapLimitClaimed\":false";
    out += ",\"businessClockTicks\":" + std::to_string(s.business_clock_ticks);
    out += ",\"hardCaps\":{";
    out += "\"maxWindows\":" + std::to_string(s.hard_caps.max_windows);
    out += ",\"maxInFlightRequests\":" + std::to_string(s.hard_caps.max_in_flight_requests);
    out += ",\"maxQueueDepth\":" + std::to_string(s.hard_caps.max_queue_depth);
    out += ",\"maxCachedFramesPerClient\":" + std::to_string(s.hard_caps.max_cached_frames_per_client);
    out += ",\"maxTotalCachedFrameBytes\":" + std::to_string(s.hard_caps.max_total_cached_frame_bytes);
    out += ",\"maxEncodeConcurrency\":" + std::to_string(s.hard_caps.max_encode_concurrency);
    out += ",\"maxEvidenceBytes\":" + std::to_string(s.hard_caps.max_evidence_bytes) + "}";
    out += ",\"softTelemetry\":{";
    out += "\"softReadbackBudgetBytes\":" + std::to_string(s.soft_budgets.soft_readback_budget_bytes);
    out += ",\"softTextureBudgetBytes\":" + std::to_string(s.soft_budgets.soft_texture_budget_bytes);
    out += ",\"estimatedReadbackBytes\":" + std::to_string(s.estimated_readback_bytes);
    out += ",\"estimatedTextureBytes\":" + std::to_string(s.estimated_texture_bytes);
    out += ",\"estimatedSnapshotBytes\":" + std::to_string(s.estimated_snapshot_bytes) + "}";
    out += ",\"usage\":{";
    out += "\"liveWindows\":" + std::to_string(s.live_windows);
    out += ",\"inFlightRequests\":" + std::to_string(s.in_flight_requests);
    out += ",\"queuedRequests\":" + std::to_string(s.queued_requests);
    out += ",\"activeEncoders\":" + std::to_string(s.active_encoders);
    out += ",\"totalCachedFrames\":" + std::to_string(s.total_cached_frames);
    out += ",\"totalCachedFrameBytes\":" + std::to_string(s.total_cached_frame_bytes);
    out += ",\"reservedEvidenceBytes\":" + std::to_string(s.reserved_evidence_bytes);
    out += ",\"evictedSlowClientFrames\":" + std::to_string(s.evicted_slow_client_frames);
    out += ",\"degradedAdmissions\":" + std::to_string(s.degraded_admissions);
    out += ",\"queuedAdmissions\":" + std::to_string(s.queued_admissions);
    out += ",\"rejectedAdmissions\":" + std::to_string(s.rejected_admissions) + "}}";
    return out;
}

} // namespace

std::string_view to_string(BudgetAdmissionStatus status) noexcept {
    switch (status) {
    case BudgetAdmissionStatus::AdmittedFullRate: return "admitted_full_rate";
    case BudgetAdmissionStatus::DegradedDownsampled: return "degraded_downsampled";
    case BudgetAdmissionStatus::QueuedWithBackpressure: return "queued_with_backpressure";
    case BudgetAdmissionStatus::RejectedOverHardCap: return "rejected_over_hard_cap";
    }
    return "admitted_full_rate";
}

std::string_view to_string(CleanupTrigger trigger) noexcept {
    switch (trigger) {
    case CleanupTrigger::ClientDisconnect: return "client_disconnect";
    case CleanupTrigger::ParentExit: return "parent_exit";
    case CleanupTrigger::AppCrash: return "app_crash";
    case CleanupTrigger::LeaseExpired: return "lease_expired";
    }
    return "client_disconnect";
}

std::string_view to_string(ReapOwnershipVerdict verdict) noexcept {
    switch (verdict) {
    case ReapOwnershipVerdict::OwnedAndVerified: return "owned_and_verified";
    case ReapOwnershipVerdict::RejectedInvalidPid: return "rejected_invalid_pid";
    case ReapOwnershipVerdict::RejectedCrossWorktreeOrRun: return "rejected_cross_worktree_or_run";
    case ReapOwnershipVerdict::RejectedTokenMismatch: return "rejected_token_mismatch";
    case ReapOwnershipVerdict::RejectedPidReused: return "rejected_pid_reused";
    }
    return "rejected_invalid_pid";
}

CdpResourceBudgetManager::CdpResourceBudgetManager(DevSession& session,
                                                   CdpRouter& router,
                                                   std::string budget_ticket_id,
                                                   HardResourceCaps hard_caps,
                                                   SoftResourceBudgets soft_budgets)
    : session_(session),
      budget_ticket_id_(std::move(budget_ticket_id)),
      hard_caps_(hard_caps),
      soft_budgets_(soft_budgets) {
    router.register_session_detach_listener([this](std::string_view sid, std::string_view) {
        (void)this->reap_resources(CleanupTrigger::ClientDisconnect, sid, nullptr);
    });
}

void CdpResourceBudgetManager::configure_budgets(HardResourceCaps hard_caps,
                                                 SoftResourceBudgets soft_budgets) {
    std::lock_guard<std::mutex> lock(mutex_);
    hard_caps_ = hard_caps;
    soft_budgets_ = soft_budgets;
    for (const auto& [sid, _] : client_frames_) {
        evict_over_budget_frames_locked(sid);
    }
}

uint64_t CdpResourceBudgetManager::advance_business_clock(uint64_t delta_ticks) {
    std::lock_guard<std::mutex> lock(mutex_);
    business_clock_ticks_ += std::max<uint64_t>(1ULL, delta_ticks);
    return business_clock_ticks_;
}

BudgetWorkAdmissionReceipt CdpResourceBudgetManager::admit_work(
    std::string_view cdp_session_id,
    bool requires_encoder,
    uint64_t estimated_readback_bytes,
    bool allow_queue,
    bool client_idle) {
    std::lock_guard<std::mutex> lock(mutex_);
    // Advance business clock on every scheduling tick to prove degradation NEVER pauses app clock!
    ++business_clock_ticks_;

    if (!lease_active_) {
        ++rejected_admissions_;
        return BudgetWorkAdmissionReceipt{
            .permit_id = 0,
            .status = BudgetAdmissionStatus::RejectedOverHardCap,
            .downsample_scale_pct = 0,
            .business_clock_paused = false,
            .business_clock_ticks = business_clock_ticks_,
            .reason = "lease_inactive_or_expired",
        };
    }

    uint32_t in_flight = 0;
    uint32_t queued = 0;
    uint32_t encoders = 0;
    uint64_t cur_readback = 0;
    for (const auto& [_, p] : permits_) {
        if (p.queued) ++queued;
        else ++in_flight;
        if (p.holds_encoder && !p.queued) ++encoders;
        cur_readback += p.readback_bytes;
    }

    const bool over_inflight = (in_flight >= hard_caps_.max_in_flight_requests);
    const bool over_encoder = (requires_encoder && encoders >= hard_caps_.max_encode_concurrency);

    if (over_inflight || over_encoder) {
        if (allow_queue && queued < hard_caps_.max_queue_depth) {
            const uint64_t pid = next_permit_id_++;
            permits_[pid] = ActivePermit{
                .permit_id = pid,
                .cdp_session_id = std::string(cdp_session_id),
                .queued = true,
                .holds_encoder = requires_encoder,
                .readback_bytes = estimated_readback_bytes / 2ULL,
            };
            ++queued_admissions_;
            return BudgetWorkAdmissionReceipt{
                .permit_id = pid,
                .status = BudgetAdmissionStatus::QueuedWithBackpressure,
                .downsample_scale_pct = 50,
                .business_clock_paused = false,
                .business_clock_ticks = business_clock_ticks_,
                .reason = over_encoder ? "encode_concurrency_saturated_queued"
                                       : "in_flight_cap_saturated_queued",
            };
        }
        ++rejected_admissions_;
        return BudgetWorkAdmissionReceipt{
            .permit_id = 0,
            .status = BudgetAdmissionStatus::RejectedOverHardCap,
            .downsample_scale_pct = 0,
            .business_clock_paused = false,
            .business_clock_ticks = business_clock_ticks_,
            .reason = over_encoder ? "encode_concurrency_hard_cap_exceeded"
                                   : "in_flight_hard_cap_exceeded",
        };
    }

    const bool soft_degrade =
        client_idle ||
        (cur_readback + estimated_readback_bytes > soft_budgets_.soft_readback_budget_bytes);
    const uint64_t effective_readback =
        soft_degrade ? (estimated_readback_bytes / 2ULL) : estimated_readback_bytes;
    const uint64_t pid = next_permit_id_++;
    permits_[pid] = ActivePermit{
        .permit_id = pid,
        .cdp_session_id = std::string(cdp_session_id),
        .queued = false,
        .holds_encoder = requires_encoder,
        .readback_bytes = effective_readback,
    };

    if (soft_degrade) {
        ++degraded_admissions_;
        return BudgetWorkAdmissionReceipt{
            .permit_id = pid,
            .status = BudgetAdmissionStatus::DegradedDownsampled,
            .downsample_scale_pct = 50,
            .business_clock_paused = false,
            .business_clock_ticks = business_clock_ticks_,
            .reason = client_idle ? "idle_client_capture_downsampled_clock_running"
                                  : "soft_readback_budget_downsampled_clock_running",
        };
    }
    return BudgetWorkAdmissionReceipt{
        .permit_id = pid,
        .status = BudgetAdmissionStatus::AdmittedFullRate,
        .downsample_scale_pct = 100,
        .business_clock_paused = false,
        .business_clock_ticks = business_clock_ticks_,
        .reason = "within_budget",
    };
}

bool CdpResourceBudgetManager::release_work(uint64_t permit_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = permits_.find(permit_id);
    if (it == permits_.end()) return false;
    permits_.erase(it);

    // Promote oldest queued permit if capacity freed up
    uint32_t in_flight = 0;
    uint32_t encoders = 0;
    for (const auto& [_, p] : permits_) {
        if (!p.queued) {
            ++in_flight;
            if (p.holds_encoder) ++encoders;
        }
    }
    uint64_t promote_id = 0;
    for (const auto& [id, p] : permits_) {
        if (!p.queued) continue;
        if (in_flight < hard_caps_.max_in_flight_requests &&
            (!p.holds_encoder || encoders < hard_caps_.max_encode_concurrency)) {
            if (promote_id == 0 || id < promote_id) promote_id = id;
        }
    }
    if (promote_id != 0) {
        permits_[promote_id].queued = false;
    }
    return true;
}

void CdpResourceBudgetManager::evict_over_budget_frames_locked(std::string_view cdp_session_id) {
    auto total_bytes = [&]() -> uint64_t {
        uint64_t sum = 0;
        for (const auto& [_, q] : client_frames_) {
            for (const auto& f : q) sum += f.frame_bytes;
        }
        return sum;
    };

    auto it = client_frames_.find(std::string(cdp_session_id));
    if (it != client_frames_.end()) {
        while (it->second.size() > hard_caps_.max_cached_frames_per_client) {
            it->second.pop_front();
            ++evicted_slow_client_frames_;
        }
    }

    while (total_bytes() > hard_caps_.max_total_cached_frame_bytes) {
        // Evict oldest frame from the client queue holding the most frames
        std::string victim_sid;
        size_t max_len = 0;
        for (const auto& [sid, q] : client_frames_) {
            if (q.size() > max_len) {
                max_len = q.size();
                victim_sid = sid;
            }
        }
        if (max_len == 0) break;
        client_frames_[victim_sid].pop_front();
        ++evicted_slow_client_frames_;
    }
}

size_t CdpResourceBudgetManager::cache_client_frame(std::string_view cdp_session_id,
                                                    uint64_t frame_id,
                                                    uint64_t frame_bytes,
                                                    uint64_t gpu_texture_estimate_bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lease_active_ || hard_caps_.max_cached_frames_per_client == 0) return 0;
    auto& q = client_frames_[std::string(cdp_session_id)];
    q.push_back(CachedFrameSlot{
        .frame_id = frame_id,
        .frame_bytes = frame_bytes,
        .texture_bytes = gpu_texture_estimate_bytes,
    });
    evict_over_budget_frames_locked(cdp_session_id);
    return q.size();
}

size_t CdpResourceBudgetManager::ack_client_frames(std::string_view cdp_session_id,
                                                   uint64_t up_to_frame_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = client_frames_.find(std::string(cdp_session_id));
    if (it == client_frames_.end()) return 0;
    size_t acked = 0;
    while (!it->second.empty() && it->second.front().frame_id <= up_to_frame_id) {
        it->second.pop_front();
        ++acked;
    }
    return acked;
}

bool CdpResourceBudgetManager::reserve_evidence_bytes(uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lease_active_ || reserved_evidence_bytes_ + bytes > hard_caps_.max_evidence_bytes) {
        return false;
    }
    reserved_evidence_bytes_ += bytes;
    estimated_snapshot_bytes_ = reserved_evidence_bytes_ / 2ULL;
    return true;
}

ReapOwnershipVerdict CdpResourceBudgetManager::verify_process_ownership(
    const ProcessOwnershipCandidate& live_candidate,
    int64_t start_time_tolerance_ns) const {
    const auto* proc = session_.active_process();
    if (!proc) return ReapOwnershipVerdict::RejectedInvalidPid;
    const auto& cfg = proc->config();

    if (cfg.pid <= 0 || live_candidate.pid <= 0 || cfg.pid != live_candidate.pid) {
        return ReapOwnershipVerdict::RejectedInvalidPid;
    }
    if (cfg.worktree_id != live_candidate.worktree_id ||
        cfg.application_run_id != live_candidate.application_run_id) {
        return ReapOwnershipVerdict::RejectedCrossWorktreeOrRun;
    }
    if (cfg.run_token.empty() || cfg.run_token != live_candidate.run_token) {
        return ReapOwnershipVerdict::RejectedTokenMismatch;
    }
    const int64_t diff = std::llabs(live_candidate.start_time_ns - cfg.start_time_ns);
    if (diff > std::max<int64_t>(0LL, start_time_tolerance_ns)) {
        return ReapOwnershipVerdict::RejectedPidReused;
    }
    return ReapOwnershipVerdict::OwnedAndVerified;
}

ResourceReapReceipt CdpResourceBudgetManager::reclaim_session_locked(
    std::string_view cdp_session_id) {
    ResourceReapReceipt rec;
    rec.trigger = CleanupTrigger::ClientDisconnect;
    rec.ownership_verdict = ReapOwnershipVerdict::OwnedAndVerified;

    auto fit = client_frames_.find(std::string(cdp_session_id));
    if (fit != client_frames_.end()) {
        rec.reclaimed_cached_frames = fit->second.size();
        for (const auto& f : fit->second) rec.reclaimed_cached_bytes += f.frame_bytes;
        client_frames_.erase(fit);
    }

    for (auto it = permits_.begin(); it != permits_.end();) {
        if (it->second.cdp_session_id == cdp_session_id) {
            ++rec.reclaimed_permits;
            it = permits_.erase(it);
        } else {
            ++it;
        }
    }
    rec.detail = "client_session_buffers_and_permits_reclaimed";
    return rec;
}

ResourceReapReceipt CdpResourceBudgetManager::reap_resources(
    CleanupTrigger trigger,
    std::string_view cdp_session_id,
    const ProcessOwnershipCandidate* live_candidate) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (trigger == CleanupTrigger::ClientDisconnect) {
        return reclaim_session_locked(cdp_session_id);
    }

    ResourceReapReceipt rec;
    rec.trigger = trigger;
    rec.killed_by_process_name = false;

    if (live_candidate != nullptr) {
        rec.ownership_verdict = verify_process_ownership(*live_candidate);
        rec.process_signal_allowed =
            (rec.ownership_verdict == ReapOwnershipVerdict::OwnedAndVerified);
        // CRITICAL: If candidate belongs to a DIFFERENT worktree or run, abort immediately without
        // touching our own active session!
        if (rec.ownership_verdict == ReapOwnershipVerdict::RejectedCrossWorktreeOrRun ||
            rec.ownership_verdict == ReapOwnershipVerdict::RejectedTokenMismatch) {
            rec.lease_converged = false;
            rec.detail = "refused_cross_instance_or_token_mismatch_reap";
            return rec;
        }
    } else {
        rec.ownership_verdict = ReapOwnershipVerdict::OwnedAndVerified;
        rec.process_signal_allowed = true;
    }

    // Converge owned run's in-memory frames, permits, windows, and lease ticket
    for (const auto& [_, q] : client_frames_) {
        rec.reclaimed_cached_frames += q.size();
        for (const auto& f : q) rec.reclaimed_cached_bytes += f.frame_bytes;
    }
    client_frames_.clear();
    rec.reclaimed_permits = permits_.size();
    permits_.clear();
    lease_active_ = false;
    lease_converged_ = true;
    rec.lease_converged = true;

    if (auto* proc = session_.active_process()) {
        rec.closed_windows = proc->live_window_count();
        if (rec.process_signal_allowed || trigger == CleanupTrigger::AppCrash ||
            trigger == CleanupTrigger::LeaseExpired || trigger == CleanupTrigger::ParentExit) {
            for (const auto& w : proc->live_windows()) {
                (void)proc->close_window(w.target_id);
            }
        }
    }

    rec.detail = rec.process_signal_allowed
                     ? "run_resources_and_lease_converged_verified_pid"
                     : "lease_converged_without_signaling_reused_pid";
    return rec;
}

RunResourceLedgerSnapshot CdpResourceBudgetManager::ledger_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    RunResourceLedgerSnapshot s;
    s.worktree_id = session_.worktree_id();
    if (const auto* proc = session_.active_process()) {
        s.application_run_id = proc->config().application_run_id;
        s.live_windows = static_cast<uint32_t>(proc->live_window_count());
    }
    s.budget_ticket_id = budget_ticket_id_;
    s.lease_active = lease_active_;
    s.lease_converged = lease_converged_;
    s.business_clock_paused = false;
    s.hard_arbitrary_app_heap_limit_claimed = false;
    s.hard_caps = hard_caps_;
    s.soft_budgets = soft_budgets_;
    s.business_clock_ticks = business_clock_ticks_;
    s.reserved_evidence_bytes = reserved_evidence_bytes_;
    s.estimated_snapshot_bytes = estimated_snapshot_bytes_;
    s.evicted_slow_client_frames = evicted_slow_client_frames_;
    s.degraded_admissions = degraded_admissions_;
    s.queued_admissions = queued_admissions_;
    s.rejected_admissions = rejected_admissions_;

    for (const auto& [_, p] : permits_) {
        if (p.queued) ++s.queued_requests;
        else ++s.in_flight_requests;
        if (p.holds_encoder && !p.queued) ++s.active_encoders;
        s.estimated_readback_bytes += p.readback_bytes;
    }
    for (const auto& [_, q] : client_frames_) {
        s.total_cached_frames += static_cast<uint32_t>(q.size());
        for (const auto& f : q) {
            s.total_cached_frame_bytes += f.frame_bytes;
            s.estimated_texture_bytes += f.texture_bytes;
        }
    }
    return s;
}

std::string CdpResourceBudgetManager::ledger_json() const {
    return format_ledger_json(ledger_snapshot());
}

bool CdpResourceBudgetManager::append_ledger_jsonl(std::string_view ledger_file_path) const {
    if (ledger_file_path.empty()) return false;
    const std::filesystem::path p(ledger_file_path);
    std::error_code ec;
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream out(p, std::ios::app);
    if (!out) return false;
    out << ledger_json() << "\n";
    return static_cast<bool>(out);
}

CdpDomainHandlerResult CdpResourceBudgetManager::handle_kovadev_command(
    DevSession& /*session*/,
    const CdpDomainDispatchContext& ctx) {
    if (ctx.method == "KovaDev.getResourceLedger") {
        const std::string flush_path = ctx.params.at("appendJsonlPath").text();
        if (!flush_path.empty()) {
            (void)append_ledger_jsonl(flush_path);
        }
        return {.handled = true, .ok = true, .result_json = ledger_json()};
    }

    if (ctx.method == "KovaDev.configureResourceBudget") {
        if (ctx.session_role != "controller") {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrCapabilityUnsupported,
                    .error_message = "OBSERVER_READ_ONLY: controller required"};
        }
        auto cur = ledger_snapshot();
        HardResourceCaps h = cur.hard_caps;
        SoftResourceBudgets s = cur.soft_budgets;
        if (auto n = ctx.params.at("maxWindows").number<int64_t>())
            h.max_windows = static_cast<uint32_t>(std::max<int64_t>(1, *n));
        if (auto n = ctx.params.at("maxInFlightRequests").number<int64_t>())
            h.max_in_flight_requests = static_cast<uint32_t>(std::max<int64_t>(1, *n));
        if (auto n = ctx.params.at("maxQueueDepth").number<int64_t>())
            h.max_queue_depth = static_cast<uint32_t>(std::max<int64_t>(0, *n));
        if (auto n = ctx.params.at("maxCachedFramesPerClient").number<int64_t>())
            h.max_cached_frames_per_client = static_cast<uint32_t>(std::max<int64_t>(1, *n));
        if (auto n = ctx.params.at("maxTotalCachedFrameBytes").number<int64_t>())
            h.max_total_cached_frame_bytes = static_cast<uint64_t>(std::max<int64_t>(1024, *n));
        if (auto n = ctx.params.at("maxEncodeConcurrency").number<int64_t>())
            h.max_encode_concurrency = static_cast<uint32_t>(std::max<int64_t>(1, *n));
        if (auto n = ctx.params.at("maxEvidenceBytes").number<int64_t>())
            h.max_evidence_bytes = static_cast<uint64_t>(std::max<int64_t>(1024, *n));
        if (auto n = ctx.params.at("softReadbackBudgetBytes").number<int64_t>())
            s.soft_readback_budget_bytes = static_cast<uint64_t>(std::max<int64_t>(1024, *n));
        configure_budgets(h, s);
        return {.handled = true, .ok = true, .result_json = ledger_json()};
    }

    if (ctx.method == "KovaDev.admitBudgetWork") {
        const bool req_enc = ctx.params.at("requiresEncoder").flag();
        const uint64_t rb = static_cast<uint64_t>(
            std::max<int64_t>(0, ctx.params.at("estimatedReadbackBytes").number<int64_t>().value_or(0)));
        const bool allow_q = ctx.params.at("allowQueue").flag();
        const bool idle = ctx.params.at("clientIdle").flag();
        const auto rec = admit_work(ctx.cdp_session_id, req_enc, rb, allow_q, idle);
        if (rec.status == BudgetAdmissionStatus::RejectedOverHardCap) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrResourceOverBudget,
                    .error_message = "RESOURCE_OVER_HARD_CAP: " + rec.reason};
        }
        std::string out = "{";
        out += "\"permitId\":" + std::to_string(rec.permit_id);
        out += ",\"status\":" + json_quote(to_string(rec.status));
        out += ",\"downsampleScalePct\":" + std::to_string(rec.downsample_scale_pct);
        out += ",\"businessClockPaused\":false";
        out += ",\"businessClockTicks\":" + std::to_string(rec.business_clock_ticks);
        out += ",\"reason\":" + json_quote(rec.reason) + "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    if (ctx.method == "KovaDev.releaseBudgetWork") {
        const uint64_t pid = static_cast<uint64_t>(
            std::max<int64_t>(0, ctx.params.at("permitId").number<int64_t>().value_or(0)));
        if (pid == 0 || !release_work(pid)) {
            return {.handled = true,
                    .ok = false,
                    .error_code = kCdpErrInvalidRequest,
                    .error_message = "INVALID_PERMIT_ID"};
        }
        return {.handled = true, .ok = true, .result_json = "{\"ok\":true}"};
    }

    if (ctx.method == "KovaDev.cacheClientFrame") {
        const uint64_t fid = static_cast<uint64_t>(
            std::max<int64_t>(1, ctx.params.at("frameId").number<int64_t>().value_or(1)));
        const uint64_t fbytes = static_cast<uint64_t>(
            std::max<int64_t>(1, ctx.params.at("frameBytes").number<int64_t>().value_or(4096)));
        const uint64_t tbytes = static_cast<uint64_t>(
            std::max<int64_t>(0, ctx.params.at("textureEstimateBytes").number<int64_t>().value_or(8192)));
        const size_t retained = cache_client_frame(ctx.cdp_session_id, fid, fbytes, tbytes);
        return {.handled = true,
                .ok = true,
                .result_json = "{\"retainedFrames\":" + std::to_string(retained) + "}"};
    }

    if (ctx.method == "KovaDev.reapResources") {
        const CleanupTrigger trig =
            parse_cleanup_trigger(ctx.params.at("trigger").text("client_disconnect"));
        ProcessOwnershipCandidate cand;
        const ProcessOwnershipCandidate* cand_ptr = nullptr;
        if (ctx.params.at("candidate").is_object()) {
            const auto c = ctx.params.at("candidate");
            cand.worktree_id = c.at("worktreeId").text();
            cand.application_run_id = c.at("applicationRunId").text();
            cand.pid = c.at("pid").number<int64_t>().value_or(0);
            cand.start_time_ns = c.at("startTimeNs").number<int64_t>().value_or(0);
            cand.run_token = c.at("runToken").text();
            cand_ptr = &cand;
        }
        const auto rep = reap_resources(trig, ctx.cdp_session_id, cand_ptr);
        std::string out = "{";
        out += "\"trigger\":" + json_quote(to_string(rep.trigger));
        out += ",\"ownershipVerdict\":" + json_quote(to_string(rep.ownership_verdict));
        out += ",\"processSignalAllowed\":" +
               std::string(rep.process_signal_allowed ? "true" : "false");
        out += ",\"killedByProcessName\":false";
        out += ",\"leaseConverged\":" + std::string(rep.lease_converged ? "true" : "false");
        out += ",\"reclaimedCachedFrames\":" + std::to_string(rep.reclaimed_cached_frames);
        out += ",\"reclaimedCachedBytes\":" + std::to_string(rep.reclaimed_cached_bytes);
        out += ",\"reclaimedPermits\":" + std::to_string(rep.reclaimed_permits);
        out += ",\"closedWindows\":" + std::to_string(rep.closed_windows);
        out += ",\"detail\":" + json_quote(rep.detail) + "}";
        return {.handled = true, .ok = true, .result_json = std::move(out)};
    }

    return {.handled = false};
}

void install_cdp_resource_budget_handlers(CdpRouter& router, CdpResourceBudgetManager& manager) {
    router.register_domain_handler(
        "KovaDev", [&manager](DevSession& s, const CdpDomainDispatchContext& ctx) {
            return manager.handle_kovadev_command(s, ctx);
        });
}

} // namespace kova::dev
