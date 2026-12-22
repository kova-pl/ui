#include "kova/pal/kova_render_pal.h"
#include "gpu_offscreen_tape.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace {
using Microsoft::WRL::ComPtr;
struct D3dVertex { float x, y; float rgba[4]; };

void unpack_rgba(uint32_t packed, float out[4]) {
    out[0] = static_cast<float>((packed >> 24) & 0xffu) / 255.0f;
    out[1] = static_cast<float>((packed >> 16) & 0xffu) / 255.0f;
    out[2] = static_cast<float>((packed >> 8) & 0xffu) / 255.0f;
    out[3] = static_cast<float>(packed & 0xffu) / 255.0f;
}

bool create_device(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context,
    uint32_t* driver_kind) {
    if (driver_kind) *driver_kind = KOVA_PAL_GPU_DRIVER_UNAVAILABLE;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    if (SUCCEEDED(hr) && device && context) {
        if (driver_kind) *driver_kind = KOVA_PAL_GPU_DRIVER_D3D11_HARDWARE;
        return true;
    }
    device.Reset();
    context.Reset();
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &level, 1,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    if (SUCCEEDED(hr) && device && context && driver_kind) {
        *driver_kind = KOVA_PAL_GPU_DRIVER_D3D11_WARP;
    }
    return SUCCEEDED(hr) && device && context;
}

bool build_vertices(const std::vector<KovaGpuTapeRect>& rects, std::vector<D3dVertex>& out) {
    for (const auto& r : rects) {
        if (!(r.w >= 0.0f) || !(r.h >= 0.0f)) return false;
        float color[4];
        unpack_rgba(r.rgba, color);
        const D3dVertex a{r.x, r.y, {color[0], color[1], color[2], color[3]}};
        const D3dVertex b{r.x + r.w, r.y, {color[0], color[1], color[2], color[3]}};
        const D3dVertex c{r.x, r.y + r.h, {color[0], color[1], color[2], color[3]}};
        const D3dVertex d{r.x + r.w, r.y + r.h, {color[0], color[1], color[2], color[3]}};
        out.insert(out.end(), {a, b, c, b, d, c});
    }
    return true;
}

const char* kova_vs_source = R"HLSL(
cbuffer Viewport : register(b0) { float2 viewport; };
struct VSIn { float2 pos : POSITION; float4 color : COLOR; };
struct VSOut { float4 pos : SV_POSITION; float4 color : COLOR; };
VSOut main(VSIn input) {
    VSOut output;
    output.pos = float4(input.pos.x / viewport.x * 2.0 - 1.0,
        1.0 - input.pos.y / viewport.y * 2.0, 0.0, 1.0);
    output.color = input.color;
    return output;
}
)HLSL";
const char* kova_ps_source = R"HLSL(
struct PSIn { float4 pos : SV_POSITION; float4 color : COLOR; };
float4 main(PSIn input) : SV_TARGET { return input.color; }
)HLSL";
}

extern "C" bool kova_pal_gpu_offscreen_probe(void) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    return create_device(device, context, nullptr);
}

extern "C" uint32_t kova_pal_gpu_offscreen_driver_kind(void) {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    uint32_t driver_kind = KOVA_PAL_GPU_DRIVER_UNAVAILABLE;
    create_device(device, context, &driver_kind);
    return driver_kind;
}

extern "C" bool kova_pal_gpu_offscreen_replay_rgba(uint8_t* rgba, uint32_t width, uint32_t height,
    uint32_t stride, const uint8_t* tape_bytes, size_t tape_len, const float*, size_t,
    const kova_ui_rect_c_t* clip_rects, size_t clip_count, bool clear_clips) {
    if (!rgba || !tape_bytes || tape_len == 0 || width == 0 || height == 0 || stride < width * 4u) return false;
    if (clip_count != 0 || !clear_clips) return false;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    if (!create_device(device, context, nullptr)) return false;

    std::vector<KovaGpuTapeRect> rects;
    if (!kova_gpu_decode_tape(tape_bytes, tape_len, rects)) return false;
    std::vector<D3dVertex> vertices;
    if (!build_vertices(rects, vertices)) return false;

    ComPtr<ID3DBlob> vs_blob, ps_blob, errors;
    if (FAILED(D3DCompile(kova_vs_source, strlen(kova_vs_source), nullptr, nullptr, nullptr,
            "main", "vs_5_0", 0, 0, &vs_blob, &errors)) ||
        FAILED(D3DCompile(kova_ps_source, strlen(kova_ps_source), nullptr, nullptr, nullptr,
            "main", "ps_5_0", 0, 0, &ps_blob, &errors))) return false;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs)) ||
        FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps))) return false;
    const D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D11InputLayout> input_layout;
    if (FAILED(device->CreateInputLayout(layout, 2, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &input_layout))) return false;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width; desc.Height = height; desc.MipLevels = 1; desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> gpu_texture;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &gpu_texture))) return false;
    ComPtr<ID3D11RenderTargetView> target;
    if (FAILED(device->CreateRenderTargetView(gpu_texture.Get(), nullptr, &target))) return false;

    D3D11_BUFFER_DESC vertex_desc{};
    vertex_desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(D3dVertex));
    vertex_desc.Usage = D3D11_USAGE_DEFAULT; vertex_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA vertex_data{vertices.data(), 0, 0};
    ComPtr<ID3D11Buffer> vertex_buffer;
    if (vertex_desc.ByteWidth > 0 && FAILED(device->CreateBuffer(&vertex_desc, &vertex_data, &vertex_buffer))) return false;
    D3D11_BUFFER_DESC viewport_desc{sizeof(float) * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    const float viewport[4] = {static_cast<float>(width), static_cast<float>(height), 0.0f, 0.0f};
    D3D11_SUBRESOURCE_DATA viewport_data{viewport, 0, 0};
    ComPtr<ID3D11Buffer> viewport_buffer;
    if (FAILED(device->CreateBuffer(&viewport_desc, &viewport_data, &viewport_buffer))) return false;

    const float clear[4] = {0, 0, 0, 0};
    context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    context->ClearRenderTargetView(target.Get(), clear);
    context->VSSetShader(vs.Get(), nullptr, 0);
    context->PSSetShader(ps.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, viewport_buffer.GetAddressOf());
    context->IASetInputLayout(input_layout.Get());
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D11_VIEWPORT viewport_state{
        0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f,
    };
    context->RSSetViewports(1, &viewport_state);
    if (!vertices.empty()) {
        const UINT stride_bytes = sizeof(D3dVertex), offset = 0;
        context->IASetVertexBuffers(0, 1, vertex_buffer.GetAddressOf(), &stride_bytes, &offset);
        context->Draw(static_cast<UINT>(vertices.size()), 0);
    }
    context->Flush();

    desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    context->CopyResource(staging.Get(), gpu_texture.Get());
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return false;
    const UINT row_bytes = width * 4u;
    for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(rgba + static_cast<size_t>(y) * stride,
            static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch, row_bytes);
    }
    context->Unmap(staging.Get(), 0);
    return true;
}
