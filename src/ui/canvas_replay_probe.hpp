#pragma once

#include "kova/ui/canvas.hpp"

#include <cstddef>

namespace kova::ui::canvas_detail {

// Backend-neutral path segment counter (excludes MoveTo and ClosePath).
size_t count_replay_path_segments(CanvasFrame frame, AnimSnapshot slots);

} // namespace kova::ui::canvas_detail
