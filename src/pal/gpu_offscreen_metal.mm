#include "kova/pal/kova_render_pal.h"

#import <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {
bool valid_capture_args(uint8_t* rgba, uint32_t width, uint32_t height, uint32_t stride,
    const uint8_t* tape_bytes, size_t tape_len) {
    if (!rgba || !tape_bytes || width == 0 || height == 0 || stride < width * 4u) return false;
    if (tape_len == 0 || static_cast<size_t>(height) > SIZE_MAX / stride) return false;
    return true;
}
}

extern "C" bool kova_pal_gpu_offscreen_probe(void) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    return device != nil;
}

extern "C" bool kova_pal_gpu_offscreen_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height,
    uint32_t stride, const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots,
    size_t slot_count, const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!valid_capture_args(rgba, width, height, stride, tape_bytes, tape_len)) return false;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return false;

    const size_t row_bytes = static_cast<size_t>(width) * 4u;
    std::vector<uint8_t> source(static_cast<size_t>(height) * row_bytes);
    if (!kova_pal_render_tape_replay_rgba(source.data(), width, height, static_cast<uint32_t>(row_bytes),
            tape_bytes, tape_len, anim_slots, slot_count, clip_rects, clip_count, clear_clips)) {
        return false;
    }

    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    if (!texture) return false;
    MTLRegion region = MTLRegionMake2D(0, 0, width, height);
    [texture replaceRegion:region mipmapLevel:0 withBytes:source.data() bytesPerRow:row_bytes];

    std::vector<uint8_t> readback(static_cast<size_t>(height) * row_bytes);
    [texture getBytes:readback.data() bytesPerRow:row_bytes fromRegion:region mipmapLevel:0];
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(rgba + static_cast<size_t>(y) * stride,
            readback.data() + static_cast<size_t>(y) * row_bytes, row_bytes);
    }
    return true;
}
