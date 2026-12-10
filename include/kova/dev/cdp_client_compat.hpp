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

// Pinned-version Agent CDP client compatibility subset (KOV-615 / UI N8):
// provides real native semantics for Page/DOM/Accessibility/Runtime domain enable/disable,
// Page.getFrameTree, scroll-aware DOM.getContentQuads, DOM.focus, and generation-bound
// read-only DOM.resolveNode -> Runtime.getProperties -> Runtime.releaseObject,
// while strictly rejecting Runtime.evaluate / callFunctionOn / Page.navigate (-32601).
class CdpClientCompatFacade {
public:
    CdpClientCompatFacade(DevSession& session, CdpRouter& router);

    CdpDomainHandlerResult handle_page_command(DevSession& session,
                                               const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_dom_command(DevSession& session,
                                              const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_ax_command(DevSession& session,
                                             const CdpDomainDispatchContext& ctx);
    CdpDomainHandlerResult handle_runtime_command(DevSession& session,
                                                  const CdpDomainDispatchContext& ctx);

    void purge_session_state(std::string_view cdp_session_id);
    [[nodiscard]] bool is_domain_enabled(std::string_view cdp_session_id,
                                         std::string_view domain) const;
    [[nodiscard]] size_t live_remote_object_count() const;

private:
    struct RemoteNodeObject {
        std::string object_id;
        std::string cdp_session_id;
        std::string target_id;
        uint64_t process_generation = 0;
        int64_t backend_node_id = 0;
    };

    mutable std::mutex mutex_;
    DevSession& session_;
    CdpRouter& router_;
    uint64_t next_object_seq_ = 1;
    std::unordered_map<std::string, std::unordered_set<std::string>> enabled_domains_;
    std::unordered_map<std::string, RemoteNodeObject> remote_objects_;
};

void install_cdp_client_compat_handlers(CdpRouter& router, CdpClientCompatFacade& facade);

} // namespace kova::dev
