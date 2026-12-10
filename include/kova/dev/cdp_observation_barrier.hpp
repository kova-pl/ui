#pragma once

#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace kova::dev {

struct PendingBuildBatch {
    std::string source_revision;
    std::string build_identity;
    std::string resource_path;
    bool is_checkpoint = false;
    bool continuous_animation = false;
};

struct BarrierMilestoneRecord {
    std::string stage = "capture_ready"; // build_ready|code_published|frame_ready|capture_ready|superseded
    std::string status = "ready";        // ready|superseded|coherence_failed
    bool is_checkpoint = false;
    bool continuous_animation = false;
    uint32_t coherence_retries = 0;
    std::string coherence_mode = "atomic"; // atomic|non_atomic_verified

    std::string worktree_id;
    std::string application_run_id;
    std::string source_revision;
    std::string build_identity;
    std::string target_id;
    std::string cdp_session_id;
    uint64_t code_epoch = 1;
    uint64_t state_revision = 0;
    uint64_t frame_id = 0;
    std::string content_sha256;
    std::string observation_envelope_json;
};

// Zero-sleep code-publish -> native-frame -> Agent observation barrier (KOV-617 / UI F2).
class CdpObservationBarrierManager {
public:
    CdpObservationBarrierManager(DevSession& session,
                                 CdpNativeCaptureManager& capture,
                                 size_t max_ring_size = 16);

    // Submits a burst of 1..N edit builds: coalesces non-checkpoint intermediate builds as
    // `superseded`, while strictly preserving and materializing every `is_checkpoint=true` build
    // and the final latest build!
    std::vector<BarrierMilestoneRecord> publish_build_burst(
        const std::vector<PendingBuildBatch>& burst,
        std::string_view target_id,
        std::string_view cdp_session_id,
        uint32_t max_coherence_retries = 3,
        uint32_t simulated_desync_attempts = 0);

    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    [[nodiscard]] std::vector<BarrierMilestoneRecord> history_snapshot() const;
    [[nodiscard]] size_t max_ring_size() const noexcept { return max_ring_size_; }

private:
    BarrierMilestoneRecord materialize_committed_milestone_locked(
        DevHostProcess& proc,
        const PendingBuildBatch& batch,
        std::string_view target_id,
        std::string_view cdp_session_id,
        uint32_t max_coherence_retries,
        uint32_t simulated_desync_attempts);
    void push_ring_locked(BarrierMilestoneRecord rec);

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpNativeCaptureManager& capture_;
    size_t max_ring_size_ = 16;
    std::deque<BarrierMilestoneRecord> ring_;
};

// Installs KovaDev.{publishBuildBatch,waitForFrameBarrier,getBarrierHistory} onto CdpRouter.
void install_cdp_observation_barrier_handlers(CdpRouter& router,
                                              CdpObservationBarrierManager& manager);

} // namespace kova::dev
