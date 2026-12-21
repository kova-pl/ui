#include "kova/ui_host/desktop_host_c_abi.h"

namespace {

static_assert(sizeof(kova_desktop_event_c_t) == 84,
              "desktop event ABI must remain stable while native hosts are reduced");
static_assert(offsetof(kova_desktop_event_c_t, utf8_bytes) == 52,
              "desktop event text payload offset changed");

} // namespace
