#pragma once

#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kova::dev {

enum class BudgetAdmissionStatus : uint8_t {
    AdmittedFullRate = 0,
    DegradedDownsampled = 1,
    QueuedWithBackpressure = 2,
    RejectedOverHardCap = 3,
};

enum class CleanupTrigger : uint8_t {
    ClientDisconnect = 0,
    ParentExit = 1,
    AppCrash = 2,
    LeaseExpired = 3,
};

enum class ReapOwnershipVerdict : uint8_t {
    OwnedAndVerified = 0,
    RejectedInvalidPid = 1,
    RejectedCrossWorktreeOrRun = 2,
    RejectedTokenMismatch = 3,
    RejectedPidReused = 4,
};

[[nodiscard]] std::string_view to_string(BudgetAdmissionStatus status) noexcept;
[[nodiscard]] std::string_view to_string(CleanupTrigger trigger) noexcept;
[[nodiscard]] std::string_view to_string(ReapOwnershipVerdict verdict) noexcept;

// Enforceable hard caps per `application_run_id` (KOV-625 / UI W2 consuming KOV-355 tickets).
struct HardResourceCaps {
    uint32_t max_windows = 8;
    uint32_t max_in_flight_requests = 32;
    uint32_t max_queue_depth = 16;
    uint32_t max_cached_frames_per_client = 4;
    uint64_t max_total_cached_frame_bytes = 32ULL * 1024ULL * 1024ULL;
    uint32_t max_encode_concurrency = 2;
    uint64_t max_evidence_bytes = 256ULL * 1024ULL * 1024ULL;
};

// Soft telemetry budgets — explicitly separated from hard caps; never claims arbitrary app heap cap!
struct SoftResourceBudgets {
    uint64_t soft_readback_budget_bytes = 16ULL * 1024ULL * 1024ULL;
    uint64_t soft_texture_budget_bytes = 32ULL * 1024ULL * 1024ULL;
    uint64_t soft_snapshot_budget_bytes = 8ULL * 1024ULL * 1024ULL;
};

struct BudgetWorkAdmissionReceipt {
    uint64_t permit_id = 0;
    BudgetAdmissionStatus status = BudgetAdmissionStatus::AdmittedFullRate;
    uint32_t downsample_scale_pct = 100;
    bool business_clock_paused = false; // ALWAYS false: idle/budget degradation never freezes app clock
    uint64_t business_clock_ticks = 0;
    std::string reason;
};

struct ProcessOwnershipCandidate {
    std::string worktree_id;
    std::string application_run_id;
    int64_t pid = 0;
    int64_t start_time_ns = 0;
    std::string run_token;
};

struct ResourceReapReceipt {
    CleanupTrigger trigger = CleanupTrigger::ClientDisconnect;
    ReapOwnershipVerdict ownership_verdict = ReapOwnershipVerdict::OwnedAndVerified;
    bool process_signal_allowed = false;
    bool killed_by_process_name = false; // ALWAYS false
    bool lease_converged = false;
    size_t reclaimed_cached_frames = 0;
    uint64_t reclaimed_cached_bytes = 0;
    size_t reclaimed_permits = 0;
    size_t closed_windows = 0;
    std::string detail;
};

struct RunResourceLedgerSnapshot {
    std::string worktree_id;
    std::string application_run_id;
    std::string budget_ticket_id;
    bool lease_active = true;
    bool lease_converged = false;
    bool business_clock_paused = false;
    bool hard_arbitrary_app_heap_limit_claimed = false; // Honest boundary (KOV-625)

    HardResourceCaps hard_caps{};
    SoftResourceBudgets soft_budgets{};

    uint32_t live_windows = 0;
    uint32_t in_flight_requests = 0;
    uint32_t queued_requests = 0;
    uint32_t active_encoders = 0;
    uint32_t total_cached_frames = 0;
    uint64_t total_cached_frame_bytes = 0;
    uint64_t reserved_evidence_bytes = 0;

    uint64_t estimated_readback_bytes = 0;
    uint64_t estimated_texture_bytes = 0;
    uint64_t estimated_snapshot_bytes = 0;

    uint64_t business_clock_ticks = 0;
    uint64_t evicted_slow_client_frames = 0;
    uint64_t degraded_admissions = 0;
    uint64_t queued_admissions = 0;
    uint64_t rejected_admissions = 0;
};

// UI resource budget, slow-client bounded frame eviction, and `(pid, start_time_ns, run_token)`
// targeted cleanup manager (KOV-625 / UI W2).
class CdpResourceBudgetManager {
public:
    CdpResourceBudgetManager(DevSession& session,
                             CdpRouter& router,
                             std::string budget_ticket_id = "tkt_kov355_default",
                             HardResourceCaps hard_caps = {},
                             SoftResourceBudgets soft_budgets = {});

    void configure_budgets(HardResourceCaps hard_caps, SoftResourceBudgets soft_budgets);

    // Advances the application business clock; proves idle/budget degradation never pauses it!
    uint64_t advance_business_clock(uint64_t delta_ticks = 1);

    // Admits capture / encode / query work under hard caps & soft readback telemetry.
    BudgetWorkAdmissionReceipt admit_work(std::string_view cdp_session_id,
                                          bool requires_encoder,
                                          uint64_t estimated_readback_bytes,
                                          bool allow_queue,
                                          bool client_idle = false);

    bool release_work(uint64_t permit_id);

    // Caches an outbound frame for a client with strict FIFO eviction so slow clients never
    // accumulate unbounded frames or GPU/readback memory!
    size_t cache_client_frame(std::string_view cdp_session_id,
                              uint64_t frame_id,
                              uint64_t frame_bytes,
                              uint64_t gpu_texture_estimate_bytes);

    size_t ack_client_frames(std::string_view cdp_session_id, uint64_t up_to_frame_id);

    bool reserve_evidence_bytes(uint64_t bytes);

    // Strict ownership check by `(worktree_id, application_run_id, pid, start_time_ns, run_token)`
    // — NEVER matches by process name, preventing PID-reuse spoofing & sibling worktree kills!
    [[nodiscard]] ReapOwnershipVerdict verify_process_ownership(
        const ProcessOwnershipCandidate& live_candidate,
        int64_t start_time_tolerance_ns = 1'000'000'000LL) const;

    // Executes targeted cleanup across ClientDisconnect, ParentExit, AppCrash, or LeaseExpired.
    ResourceReapReceipt reap_resources(
        CleanupTrigger trigger,
        std::string_view cdp_session_id = {},
        const ProcessOwnershipCandidate* live_candidate = nullptr);

    // Appends the run-attributed resource bill into a JSONL ledger file (KOV-355 / KOV-335).
    bool append_ledger_jsonl(std::string_view ledger_file_path) const;

    [[nodiscard]] RunResourceLedgerSnapshot ledger_snapshot() const;
    [[nodiscard]] std::string ledger_json() const;

    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

private:
    struct ActivePermit {
        uint64_t permit_id = 0;
        std::string cdp_session_id;
        bool queued = false;
        bool holds_encoder = false;
        uint64_t readback_bytes = 0;
    };

    struct CachedFrameSlot {
        uint64_t frame_id = 0;
        uint64_t frame_bytes = 0;
        uint64_t texture_bytes = 0;
    };

    void evict_over_budget_frames_locked(std::string_view cdp_session_id);
    ResourceReapReceipt reclaim_session_locked(std::string_view cdp_session_id);

    mutable std::mutex mutex_;
    DevSession& session_;
    std::string budget_ticket_id_;
    HardResourceCaps hard_caps_{};
    SoftResourceBudgets soft_budgets_{};

    bool lease_active_ = true;
    bool lease_converged_ = false;
    uint64_t next_permit_id_ = 1;
    uint64_t business_clock_ticks_ = 1;

    uint64_t reserved_evidence_bytes_ = 0;
    uint64_t estimated_snapshot_bytes_ = 0;
    uint64_t evicted_slow_client_frames_ = 0;
    uint64_t degraded_admissions_ = 0;
    uint64_t queued_admissions_ = 0;
    uint64_t rejected_admissions_ = 0;

    std::unordered_map<uint64_t, ActivePermit> permits_;
    std::unordered_map<std::string, std::deque<CachedFrameSlot>> client_frames_;
};

void install_cdp_resource_budget_handlers(CdpRouter& router, CdpResourceBudgetManager& manager);

} // namespace kova::dev
