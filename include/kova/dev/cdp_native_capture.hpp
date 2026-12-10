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

struct CaptureClipSpec {
    bool has_clip = false;
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;
    double scale = 1.0;
    double device_scale_factor = 1.0;
};

struct NativeCaptureFrame {
    bool ok = false;
    int cdp_error_code = 0;
    std::string error_code;
    std::string diagnostic;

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

// Native surface screenshot rasterizer & PNG encoder with 9-axis frame identity,
// damage bounding-box diffing, stale-texture guard, and strict zero-placeholder policy (KOV-610).
class CdpNativeCaptureManager {
public:
    explicit CdpNativeCaptureManager(DevSession& session);

    // Captures a real RGBA + RFC 2083 PNG frame from the live mounted window scene.
    NativeCaptureFrame capture_target_frame(DevHostProcess& proc,
                                            std::string_view target_id,
                                            std::string_view cdp_session_id,
                                            const CaptureClipSpec& clip = {});

    CdpDomainHandlerResult handle_page_command(DevSession& session,
                                               const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    void set_fault_injection(bool fail_backend, bool stale_texture_reuse);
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
    std::unordered_map<std::string, TargetTextureHistory> history_;
    NativeCaptureFrame last_receipt_{};
};

// Installs Page.{captureScreenshot,getLayoutMetrics} and
// KovaDev.{getLastCaptureReceipt,setCaptureFaultInjection} onto CdpRouter.
void install_cdp_native_capture_handlers(CdpRouter& router, CdpNativeCaptureManager& manager);

} // namespace kova::dev
