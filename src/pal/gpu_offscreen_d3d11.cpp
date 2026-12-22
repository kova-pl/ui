#include "kova/pal/kova_render_pal.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <wrl/client.h>

#include <cstring>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;

bool create_warp_device(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context) {
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    const HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    return SUCCEEDED(hr) && device && context;
}
}

extern "C" bool kova_pal_gpu_offscreen_probe(void) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    return create_warp_device(device, context);
}

extern "C" bool kova_pal_gpu_offscreen_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height,
    uint32_t stride, const uint8_t* tape_bytes, size_t tape_len, const float* anim_slots,
    size_t slot_count, const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || !tape_bytes || tape_len == 0 || width == 0 || height == 0 || stride < width * 4u) return false;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!create_warp_device(device, context)) return false;

    const UINT row_bytes = width * 4u;
    std::vector<uint8_t> source(static_cast<size_t>(height) * row_bytes);
    if (!kova_pal_render_tape_replay_rgba(source.data(), width, height, row_bytes,
            tape_bytes, tape_len, anim_slots, slot_count, clip_rects, clip_count, clear_clips)) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> gpu_texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &gpu_texture))) return false;
    context->UpdateSubresource(gpu_texture.Get(), 0, nullptr, source.data(), row_bytes, 0);

    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), gpu_texture.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(rgba + static_cast<size_t>(y) * stride,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, row_bytes);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}
