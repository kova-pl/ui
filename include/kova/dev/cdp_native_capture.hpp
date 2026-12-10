#pragma once

#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace kova::dev {

// 4-tier pixel provenance contract (KOV-946 / KOV-970):
// Never conflates semantic-only simulation or software/offscreen readback with a full
// WindowServer-composited native window.
enum class CaptureEvidenceKind : uint8_t {
    SimSemanticOnly = 0,
    SoftwareReference = 1,
    GpuOffscreen = 2,
    RealNativeWindow = 3,
};

[[nodiscard]] std::string_view to_string(CaptureEvidenceKind kind) noexcept;

struct CaptureClipSpec {
    bool has_clip = false;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    double scale = 1.0;
    double device_scale_factor = 1.0;
};

// Discloses OS native peer controls (NSView / GtkWidget / UIView / android.view.View)
// omitted during offscreen texture readback (KOV-970).
struct NativeIslandHoleSpec {
    int64_t backend_node_id = 0;
    std::string native_peer_id;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    bool composited_by_host = true;
};

struct OcclusionRegionSpec {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    std::string reason;
};

// Headless & hybrid capture configuration bound to controllable UiClock (KOV-946, KOV-954, KOV-970).
struct HeadlessCaptureConfig {
    bool force_offscreen_mode = false;
    bool gpu_available = true;
    bool has_unsupported_gpu_only_shader = false;
    bool require_real_native_window = false;
    bool host_composites_native_islands = true;
    uint64_t ui_clock_ms = 0;
    uint64_t ui_clock_step_seq = 0;

    // Optional real drawn surface RGBA readback overlay (OffscreenCanvas / GpuSurface, KOV-946).
    bool has_drawn_surface = false;
    uint32_t drawn_x = 0;
    uint32_t drawn_y = 0;
    uint32_t drawn_width = 0;
    uint32_t drawn_height = 0;
    std::vector<uint8_t> drawn_rgba;
};

struct CapturePixelToleranceReport {
    bool ok = false;
    uint32_t max_channel_diff = 0;
    double rmse = 0.0;
    bool within_tolerance = false;
    std::string detail;
};

[[nodiscard]] CapturePixelToleranceReport evaluate_capture_pixel_tolerance(
    const std::vector<uint8_t>& baseline_rgba,
    const std::vector<uint8_t>& candidate_rgba,
    uint32_t max_allowed_channel_diff,
    double max_allowed_rmse);

struct NativeCaptureFrame {
    bool ok = false;
    int cdp_error_code = 0;
    std::string error_code;
    std::string diagnostic;

    CaptureEvidenceKind capture_kind = CaptureEvidenceKind::SoftwareReference;
    bool software_fallback_used = false;
    uint64_t ui_clock_ms = 0;
    uint64_t build_epoch = 1;
    uint64_t gpu_device_generation = 1;
    bool gpu_device_lost_recovered = false;
    std::vector<NativeIslandHoleSpec> unrendered_native_islands;
    std::vector<OcclusionRegionSpec> occlusion_regions;

    uint32_t encoded_width = 0;
    uint32_t encoded_height = 0;
    uint32_t damage_x = 0;
    uint32_t damage_y = 0;
    uint32_t damage_width = 0;
    uint32_t damage_height = 0;
    std::vector<uint8_t> rgba_bytes;
    std::vector<uint8_t> png_bytes;
    std::string base64_png;
    std::string rgba_sha256;
    std::string png_sha256;

    std::string worktree_id;
    std::string application_run_id;
    std::string source_revision;
    std::string build_identity;
    std::string target_id;
    std::string cdp_session_id;
    uint64_t code_epoch = 1;
    uint64_t state_revision = 0;
    uint64_t frame_id = 0;
};

// Native & headless surface screenshot rasterizer & PNG encoder with 9-axis frame identity,
// 4-tier CaptureEvidenceKind, GPU->software deterministic fallback, hybrid native island honesty,
// damage bounding-box diffing, stale-texture guard, and GPU device-loss recovery (KOV-610, KOV-946, KOV-954, KOV-970, KOV-994).
class CdpNativeCaptureManager {
public:
    explicit CdpNativeCaptureManager(DevSession& session);

    // Captures a real RGBA + RFC 2083 PNG frame from the live mounted window or offscreen scene.
    NativeCaptureFrame capture_target_frame(DevHostProcess& proc,
                                            std::string_view target_id,
                                            std::string_view cdp_session_id,
                                            const CaptureClipSpec& clip = {});

    CdpDomainHandlerResult handle_page_command(DevSession& session,
                                               const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    void set_fault_injection(bool fail_backend, bool stale_texture_reuse);
    void configure_headless_capture(const HeadlessCaptureConfig& cfg);
    [[nodiscard]] HeadlessCaptureConfig headless_capture_config() const;
    bool advance_ui_clock_to(uint64_t target_ms);
    void attach_drawn_surface_readback(uint32_t x,
                                       uint32_t y,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> rgba);
    void set_hybrid_host_evidence(std::vector<NativeIslandHoleSpec> native_islands,
                                  std::vector<OcclusionRegionSpec> occlusions,
                                  bool host_composites_native_islands);
    void inject_gpu_device_loss(bool auto_recover = true);
    [[nodiscard]] uint64_t gpu_device_generation() const;
    [[nodiscard]] NativeCaptureFrame last_receipt() const;

private:
    struct TargetTextureHistory {
        uint32_t width = 0;
        uint32_t height = 0;
        uint64_t code_epoch = 0;
        uint64_t state_revision = 0;
        uint64_t published_frame_id = 0;
        std::string rgba_sha256;
        std::vector<uint8_t> last_rgba;
    };

    mutable std::mutex mutex_;
    DevSession& session_;
    bool inject_backend_failure_ = false;
    bool inject_stale_texture_reuse_ = false;
    HeadlessCaptureConfig headless_cfg_{};
    std::vector<NativeIslandHoleSpec> explicit_native_islands_;
    std::vector<OcclusionRegionSpec> explicit_occlusions_;
    bool gpu_device_lost_ = false;
    bool auto_recover_device_loss_ = true;
    uint64_t gpu_device_generation_ = 1;
    std::unordered_map<std::string, TargetTextureHistory> history_;
    NativeCaptureFrame last_receipt_{};
};

// Installs Page.{captureScreenshot,getLayoutMetrics} and
// KovaDev.{getLastCaptureReceipt,setCaptureFaultInjection,configureHeadlessCapture,advanceUiClock,setHybridHostEvidence,injectGpuDeviceLoss}.
void install_cdp_native_capture_handlers(CdpRouter& router, CdpNativeCaptureManager& manager);

} // namespace kova::dev
