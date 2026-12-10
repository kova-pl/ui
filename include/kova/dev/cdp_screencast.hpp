#pragma once

#include "kova/dev/cdp_native_capture.hpp"
#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace kova::dev {

struct ScreencastMetrics {
    bool active = false;
    uint32_t max_unacked_frames = 2;
    uint32_t every_nth_frame = 1;
    size_t unacked_count = 0;
    bool coalesced_dirty_pending = false;
    uint64_t frames_emitted = 0;
    uint64_t frames_acked = 0;
    uint64_t unchanged_skips = 0;
    uint64_t backpressure_coalesced = 0;
    uint32_t last_damage_x = 0;
    uint32_t last_damage_y = 0;
    uint32_t last_damage_width = 0;
    uint32_t last_damage_height = 0;
    std::string last_rgba_sha256;
};

// Change-driven CDP Screencast emitter with bounded unacked-frame backpressure,
// damage-rect metadata, and automatic disconnect cleanup (KOV-614 / UI N7).
class CdpScreencastManager {
public:
    CdpScreencastManager(DevSession& session,
                         CdpRouter& router,
                         CdpNativeCaptureManager& capture);

    CdpDomainHandlerResult handle_page_command(DevSession& session,
                                               const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    // Samples all active screencast sessions; emits frames ONLY when pixels changed and
    // unacked frame budget has capacity (otherwise marks coalesced_dirty_pending).
    std::vector<CdpOutboundEvent> pump_all_active_streams();

    void stop_session_stream(std::string_view cdp_session_id);
    [[nodiscard]] ScreencastMetrics session_metrics(std::string_view cdp_session_id) const;
    [[nodiscard]] size_t active_stream_count() const;

private:
    struct StreamRecord {
        std::string cdp_session_id;
        uint64_t client_id = 0;
        std::string target_id;
        bool active = false;
        uint32_t max_width = 0;
        uint32_t max_height = 0;
        uint32_t every_nth_frame = 1;
        uint32_t max_unacked_frames = 2;
        uint64_t last_observed_host_frame = 0;
        uint64_t change_seq = 0;
        bool coalesced_dirty_pending = false;
        std::string last_emitted_rgba_sha256;
        std::unordered_set<int64_t> unacked_frame_ids;
        uint64_t frames_emitted = 0;
        uint64_t frames_acked = 0;
        uint64_t unchanged_skips = 0;
        uint64_t backpressure_coalesced = 0;
        uint32_t last_damage_x = 0;
        uint32_t last_damage_y = 0;
        uint32_t last_damage_width = 0;
        uint32_t last_damage_height = 0;
    };

    bool try_sample_stream_locked(DevHostProcess& proc,
                                  StreamRecord& stream,
                                  bool force_initial,
                                  std::vector<CdpOutboundEvent>& out_events,
                                  int* out_err_code = nullptr,
                                  std::string* out_err_msg = nullptr);

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpRouter& router_;
    CdpNativeCaptureManager& capture_;
    int64_t next_screencast_frame_seq_ = 1;
    std::unordered_map<std::string, StreamRecord> streams_;
};

// Installs Page.{startScreencast,stopScreencast,screencastFrameAck} and
// KovaDev.{pumpScreencast,getScreencastMetrics} onto CdpRouter.
void install_cdp_screencast_handlers(CdpRouter& router, CdpScreencastManager& manager);

} // namespace kova::dev
