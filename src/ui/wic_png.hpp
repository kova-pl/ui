#pragma once

#if defined(_WIN32) && defined(KOVA_UI_CANVAS_D2D)

#include "kova/ui/canvas.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace kova::ui::wic_detail {

// Encodes straight (un-premultiplied) RGBA8 pixels to a lossless PNG byte stream using WIC.
std::vector<uint8_t> encode_rgba_png(const uint8_t* rgba, uint32_t width, uint32_t height);

// Decodes a PNG byte stream to straight RGBA8 using WIC; validates PNG header & bitmap limits.
CanvasBitmap decode_png(std::span<const uint8_t> bytes);

} // namespace kova::ui::wic_detail

#endif
