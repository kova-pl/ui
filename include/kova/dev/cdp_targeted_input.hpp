#pragma once

#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace kova::dev {

struct GestureSessionState {
    uint32_t pressed_buttons_mask = 0;
    uint32_t active_modifiers = 0;
    int64_t active_press_backend_node_id = 0;
    double last_pointer_x = 0.0;
    double last_pointer_y = 0.0;
    std::unordered_set<std::string> pressed_keys;
    uint64_t cleanup_epochs = 0;
};

struct TargetedInputReceipt {
    bool ok = false;
    int cdp_error_code = 0;
    std::string error_code;
    std::string method;
    std::string target_id;
    std::string cdp_session_id;
    double viewport_x = 0.0;
    double viewport_y = 0.0;
    int64_t hit_backend_node_id = 0;
    std::string hit_role;
    std::string hit_instance_id;
    std::string action_delivered = "none";   // none|accepted|dispatched|occluded|disabled|stale_target|rejected
    std::string business_outcome = "not_checked"; // never conflated with action_delivered!
    uint64_t state_revision = 0;
    uint64_t frame_id = 0;
    std::string detail;
};

// In-instance targeted input dispatcher with real paint-order/z-order hit-testing,
// occlusion & disabled checks, automatic disconnect gesture cleanup, and 4-stage outcome receipts.
class CdpTargetedInputManager {
public:
    CdpTargetedInputManager(DevSession& session, CdpRouter& router);

    CdpDomainHandlerResult handle_input_command(DevSession& session,
                                                const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_kovadev_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    void cancel_session_gestures(std::string_view cdp_session_id,
                                 std::string_view target_id = {});
    void cancel_target_gestures(std::string_view target_id);

    [[nodiscard]] GestureSessionState gesture_state(std::string_view cdp_session_id) const;
    [[nodiscard]] TargetedInputReceipt last_receipt() const;

private:
    CdpDomainHandlerResult dispatch_mouse_locked(DevHostProcess& proc,
                                                 const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult dispatch_key_locked(DevHostProcess& proc,
                                               const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult dispatch_insert_text_locked(DevHostProcess& proc,
                                                       const CdpDomainDispatchContext& ctx);

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpRouter& router_;
    std::unordered_map<std::string, GestureSessionState> session_gestures_;
    std::unordered_map<std::string, std::string> session_targets_;
    TargetedInputReceipt last_receipt_{};
};

// Installs Input.{dispatchMouseEvent,dispatchKeyEvent,insertText} and
// KovaDev.{getLastInputReceipt,getGestureState,cancelAllGestures} onto CdpRouter.
void install_cdp_targeted_input_handlers(CdpRouter& router, CdpTargetedInputManager& manager);

} // namespace kova::dev
