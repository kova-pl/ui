#pragma once

#include "kova/dev/cdp_router.hpp"
#include "kova/dev/macos_dev_host.hpp"

#include <cstdint>

namespace kova::dev {

// Encodes (node_generation, slot_id) into a 53-bit safe CDP backendNodeId:
// bits [20..51] = node_generation (>= 1), bits [0..19] = slot_id.
[[nodiscard]] constexpr int64_t make_backend_node_id(uint32_t slot_id,
                                                     uint32_t node_generation) noexcept {
    return (static_cast<int64_t>(node_generation) << 20) |
           static_cast<int64_t>(slot_id & 0xFFFFFu);
}

// Installs DOM.*, Accessibility.*, and KovaDev.{getNodeProvenance,configureRenderDiagnostics,
// recordDirtyRenderSample,getRenderDiagnostics,queryVirtualRows} handlers onto CdpRouter (KOV-608, KOV-986).
void install_cdp_dom_ax_handlers(CdpRouter& router);

} // namespace kova::dev
