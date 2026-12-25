#include "kova/pal/kova_render_pal.h"
#include "gpu_offscreen_tape.hpp"

#import <Metal/Metal.h>

#include <algorithm>
#include <cstring>
#include <vector>

namespace {
struct MetalVertex { float x, y; uint32_t rgba; }; static_assert(sizeof(MetalVertex) == 12);

static const char* kova_gpu_shader = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Vertex { packed_float2 pos; uint rgba; };
struct Out { float4 position [[position]]; float4 color; };
vertex Out kova_vs(uint id [[vertex_id]], device const Vertex* vertices [[buffer(0)]],
    constant float2& viewport [[buffer(1)]]) {
    Vertex v = vertices[id];
    float2 ndc = float2((v.pos.x / viewport.x) * 2.0 - 1.0,
        1.0 - (v.pos.y / viewport.y) * 2.0);
    Out out;
    out.position = float4(ndc, 0.0, 1.0);
    out.color = float4(float((v.rgba >> 24) & 255u), float((v.rgba >> 16) & 255u),
        float((v.rgba >> 8) & 255u), float(v.rgba & 255u)) / 255.0;
    return out;
}
fragment float4 kova_fs(Out in [[stage_in]]) { return in.color; }
)MSL";

bool build_vertices(const std::vector<KovaGpuTapeRect>& rects, std::vector<MetalVertex>& out) {
    for (const auto& r : rects) {
        if (!(r.w >= 0.0f) || !(r.h >= 0.0f)) return false;
        const MetalVertex a{r.x, r.y, r.rgba}, b{r.x + r.w, r.y, r.rgba};
        const MetalVertex c{r.x, r.y + r.h, r.rgba}, d{r.x + r.w, r.y + r.h, r.rgba};
        out.insert(out.end(), {a, b, c, b, d, c});
    }
    return true;
}
}

extern "C" bool kova_pal_gpu_offscreen_probe(void) { return MTLCreateSystemDefaultDevice() != nil; }
extern "C" uint32_t kova_pal_gpu_offscreen_driver_kind(void) { return 3; }

extern "C" bool kova_pal_gpu_offscreen_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height,
    uint32_t stride, const uint8_t* tape_bytes, size_t tape_len, const float*, size_t slot_count,
    const kova_ui_rect_c_t*, size_t clip_count, bool clear_clips) { @autoreleasepool {
    if (!rgba || !tape_bytes || tape_len == 0 || width == 0 || height == 0 || width > 16384u || height > 16384u || stride / 4u < width || height > SIZE_MAX / stride) return false;
    if (slot_count != 0 || clip_count != 0 || !clear_clips) return false;
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) return false;

    std::vector<KovaGpuTapeRect> rects;
    std::vector<MetalVertex> vertices;
    if (!kova_gpu_decode_tape(tape_bytes, tape_len, rects) || !build_vertices(rects, vertices)) return false;

    NSError* error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:[NSString stringWithUTF8String:kova_gpu_shader]
        options:nil error:&error];
    if (!library) return false;
    id<MTLFunction> vs = [library newFunctionWithName:@"kova_vs"];
    id<MTLFunction> fs = [library newFunctionWithName:@"kova_fs"];
    MTLRenderPipelineDescriptor* pipeline_desc = [[MTLRenderPipelineDescriptor alloc] init];
    if (!vs || !fs || !pipeline_desc) return false;
    pipeline_desc.vertexFunction = vs;
    pipeline_desc.fragmentFunction = fs;
    pipeline_desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:pipeline_desc error:&error];
    if (!pipeline) return false;

    MTLTextureDescriptor* texture_desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:width height:height mipmapped:NO];
    if (!texture_desc) return false;
    texture_desc.usage = MTLTextureUsageRenderTarget;
    texture_desc.storageMode = MTLStorageModeShared;
    id<MTLTexture> texture = [device newTextureWithDescriptor:texture_desc];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!texture || !queue || !command) return false;

    id<MTLBuffer> vertex_buffer = nil;
    if (!vertices.empty()) {
        vertex_buffer = [device newBufferWithBytes:vertices.data()
            length:vertices.size() * sizeof(MetalVertex) options:MTLResourceStorageModeShared];
        if (!vertex_buffer) return false;
    }

    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!pass) return false;
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return false;
    if (!vertices.empty()) {
        const float viewport[2] = { static_cast<float>(width), static_cast<float>(height) };
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:vertex_buffer offset:0 atIndex:0];
        [encoder setVertexBytes:&viewport length:sizeof(viewport) atIndex:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices.size()];
    }
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return false;

    [texture getBytes:rgba bytesPerRow:stride fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    return true;
}}
