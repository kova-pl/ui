#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "kova/pal/kova_window_shell.h"
#include <algorithm>
#include <bit>
#include <memory>
#include <vector>
#include <string>
#include <string_view>
#include <windows.h>
#include <windowsx.h>
#include <imm.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cmath>
#include <charconv>
#include <cstdio>
#include <deque>
#include <cstring>

#ifdef _MSC_VER
// Kova links COFF archives directly, without CMake's transitive link interface.
#pragma comment(lib, "user32")
#pragma comment(lib, "gdi32")
#pragma comment(lib, "d2d1")
#pragma comment(lib, "d3d11")
#pragma comment(lib, "dcomp")
#pragma comment(lib, "dwmapi")
#pragma comment(lib, "advapi32")
#pragma comment(lib, "imm32")
#pragma comment(lib, "shell32")
#endif


namespace {
std::wstring wide(const uint8_t* p, size_t len) {
    if (!p || !len || len > INT_MAX) return {};
    auto src = reinterpret_cast<const char*>(p);
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, int(len), nullptr, 0);
    std::wstring s(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, int(len), s.data(), n);
    return s;
}

std::string utf8(std::wstring_view s) {
    if (s.empty() || s.size() > INT_MAX) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

size_t prefix(std::string_view s, size_t cap) {
    if (s.size() <= cap) return s.size();
    while (cap && (s[cap] & 0xc0) == 0x80) --cap;
    return cap;
}

uint32_t mods() {
    auto down = [](int key) { return GetKeyState(key) < 0; };
    return (down(VK_SHIFT) ? KOVA_WIN_MOD_SHIFT : 0) |
           (down(VK_CONTROL) ? KOVA_WIN_MOD_CTRL : 0) |
           (down(VK_MENU) ? KOVA_WIN_MOD_ALT : 0) |
           (down(VK_LWIN) || down(VK_RWIN) ? KOVA_WIN_MOD_SUPER : 0);
}

uint32_t key(UINT vk) {
    if (vk >= VK_F1 && vk <= VK_F12) return KOVA_WIN_VKEY_F1 + (vk - VK_F1);
    switch (vk) {
    case VK_BROWSER_BACK: return KOVA_WIN_VKEY_BROWSER_BACK;
    case VK_BROWSER_FORWARD: return KOVA_WIN_VKEY_BROWSER_FORWARD;
    case VK_BROWSER_REFRESH: return KOVA_WIN_VKEY_BROWSER_REFRESH;
    case VK_BROWSER_SEARCH: return KOVA_WIN_VKEY_BROWSER_SEARCH;
    case VK_BROWSER_HOME: return KOVA_WIN_VKEY_BROWSER_HOME;
    case VK_MEDIA_PLAY_PAUSE: return KOVA_WIN_VKEY_MEDIA_PLAY_PAUSE;
    case VK_MEDIA_NEXT_TRACK: return KOVA_WIN_VKEY_MEDIA_NEXT_TRACK;
    case VK_MEDIA_PREV_TRACK: return KOVA_WIN_VKEY_MEDIA_PREV_TRACK;
    case VK_RETURN: return KOVA_WIN_VKEY_ENTER;
    case VK_TAB: return KOVA_WIN_VKEY_TAB;
    case VK_ESCAPE: return KOVA_WIN_VKEY_ESC;
    case VK_BACK: return KOVA_WIN_VKEY_BACKSPACE;
    case VK_DELETE: return KOVA_WIN_VKEY_DELETE;
    case VK_HOME: return KOVA_WIN_VKEY_HOME;
    case VK_END: return KOVA_WIN_VKEY_END;
    case VK_PRIOR: return KOVA_WIN_VKEY_PAGE_UP;
    case VK_NEXT: return KOVA_WIN_VKEY_PAGE_DOWN;
    case VK_LEFT: return KOVA_WIN_VKEY_LEFT;
    case VK_RIGHT: return KOVA_WIN_VKEY_RIGHT;
    case VK_UP: return KOVA_WIN_VKEY_UP;
    case VK_DOWN: return KOVA_WIN_VKEY_DOWN;
    default:
        if (vk >= 'A' && vk <= 'Z') return vk + 32;
        auto ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR);
        return ch >= 32 && ch <= 126 ? ch : 0;
    }
}

using Microsoft::WRL::ComPtr;
constexpr UINT kWakeMsg = WM_APP + 0x531;
constexpr UINT kTrayCallbackMsg = WM_APP + 0x4B56;
constexpr UINT kTrayIconId = 1u;

UINT taskbar_created_msg() {
    static const UINT msg = RegisterWindowMessageW(L"TaskbarCreated");
    return msg;
}

void copy_tray_tooltip(wchar_t dst[128], const std::wstring& src) {
    size_t n = std::min<size_t>(src.size(), 127u);
    if (n > 0 && IS_HIGH_SURROGATE(src[n - 1])) --n;
    if (n) memcpy(dst, src.data(), n * sizeof(wchar_t));
    dst[n] = L'\0';
}

HICON create_hicon_from_rgba(const uint8_t* rgba, uint32_t w, uint32_t h) {
    if (!rgba || !w || !h || w > 256u || h > 256u) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = LONG(w);
    bi.bmiHeader.biHeight = -LONG(h);
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }
    auto* dst = static_cast<uint8_t*>(bits);
    const size_t count = size_t(w) * size_t(h);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t r = rgba[i * 4 + 0];
        const uint8_t g = rgba[i * 4 + 1];
        const uint8_t b = rgba[i * 4 + 2];
        const uint8_t a = rgba[i * 4 + 3];
        dst[i * 4 + 0] = b;
        dst[i * 4 + 1] = g;
        dst[i * 4 + 2] = r;
        dst[i * 4 + 3] = a;
    }
    const size_t mask_stride = ((size_t(w) + 15u) / 16u) * 2u;
    std::vector<uint8_t> mask_bits(mask_stride * size_t(h), 0u);
    HBITMAP mask = CreateBitmap(int(w), int(h), 1, 1, mask_bits.data());
    if (!mask) {
        DeleteObject(color);
        return nullptr;
    }
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(color);
    DeleteObject(mask);
    return icon;
}

struct Dib {
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    uint8_t* data = nullptr;
    LONG width = 0, height = 0;

    Dib() = default;
    Dib(const Dib&) = delete;
    ~Dib() {
        if (dc) DeleteDC(dc);
        if (bitmap) DeleteObject(bitmap);
    }
    bool ensure(LONG w, LONG h) {
        if (w == width && h == height) return true;
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
        void* bits = nullptr;
        if (!dc) dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        auto next = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!next || !SelectObject(dc, next)) {
            if (next) DeleteObject(next);
            return false;
        }
        if (bitmap) DeleteObject(bitmap);
        bitmap = next;
        data = static_cast<uint8_t*>(bits);
        width = w;
        height = h;
        return true;
    }
};

struct Presenter {
    ComPtr<ID3D11Device> device;
    ComPtr<ID2D1DeviceContext> context;
    ComPtr<IDXGISwapChain1> chain;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<ID2D1Bitmap1> source;
    bool fresh = true;
    bool translucent = false;

    // A composition visual leaves the HWND's GDI redirection surface available
    // for an atomic software fallback, even after a successful flip.
    bool init(HWND hwnd, UINT w, UINT h, bool use_translucent) {
        translucent = use_translucent;
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        ComPtr<ID2D1Device> d2d;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                &device, nullptr, nullptr)) ||
            FAILED(device.As(&dxgi)) || FAILED(dxgi->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))) ||
            FAILED(D2D1CreateDevice(dxgi.Get(), nullptr, &d2d)) ||
            FAILED(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context)))
            return false;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = w;
        desc.Height = h;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = translucent ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
        return SUCCEEDED(factory->CreateSwapChainForComposition(device.Get(), &desc, nullptr, &chain)) &&
            SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&composition))) &&
            SUCCEEDED(composition->CreateTargetForHwnd(hwnd, TRUE, &target)) &&
            SUCCEEDED(composition->CreateVisual(&visual)) &&
            SUCCEEDED(visual->SetContent(chain.Get())) && SUCCEEDED(target->SetRoot(visual.Get()));
    }

    bool present(const Dib& frame, RECT dirty) {
        const UINT w = frame.width, h = frame.height;
        if (source && (source->GetPixelSize().width != w || source->GetPixelSize().height != h)) {
            context->SetTarget(nullptr);
            source.Reset();
            if (FAILED(chain->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0))) return false;
            fresh = true;
        }
        if (!source) {
            ComPtr<IDXGISurface> surface;
            ComPtr<ID2D1Bitmap1> back;
            auto alpha_mode = translucent ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE;
            auto format = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, alpha_mode);
            auto props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, format);
            if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&surface))) ||
                FAILED(context->CreateBitmapFromDxgiSurface(surface.Get(), &props, &back)) ||
                FAILED(context->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0,
                    D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, format), &source)))
                return false;
            context->SetTarget(back.Get());
            context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
        }
        if (fresh) dirty = {0, 0, frame.width, frame.height};
        auto band = D2D1::RectU(dirty.left, dirty.top, dirty.right, dirty.bottom);
        auto pixels = frame.data + (size_t(dirty.top)*w + dirty.left)*4;
        if (FAILED(source->CopyFromMemory(&band, pixels, w*4))) return false;
        auto rect = D2D1::RectF(float(dirty.left), float(dirty.top), float(dirty.right), float(dirty.bottom));
        context->BeginDraw();
        if (translucent) context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
        context->DrawBitmap(source.Get(), &rect, 1.f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, &rect);
        if (FAILED(context->EndDraw())) return false;
        DXGI_PRESENT_PARAMETERS params{};
        if (!fresh) {
            params.DirtyRectsCount = 1;
            params.pDirtyRects = &dirty;
        }
        HRESULT hr = chain->Present1(1, 0, &params);
        if (FAILED(hr) || (fresh && FAILED(composition->Commit()))) return false;
        fresh = hr != S_OK;
        return true;
    }
};

struct Ime {
    HWND hwnd;
    HIMC ctx = ImmGetContext(hwnd);
    ~Ime() { if (ctx) ImmReleaseContext(hwnd, ctx); }
    std::wstring read(DWORD field) {
        LONG n = ImmGetCompositionStringW(ctx, field, nullptr, 0);
        if (n <= 0 || n % 2) return {};
        std::wstring s(n/2, 0);
        if (ImmGetCompositionStringW(ctx, field, s.data(), n) != n) return {};
        return s;
    }
};

size_t ime_cursor_utf8(std::wstring_view s, LONG pos) {
    size_t cursor = pos > 0 ? std::min<size_t>(size_t(pos), s.size()) : 0;
    return utf8(s.substr(0, cursor)).size();
}
}

struct kova_win_shell {
    bool tracking = false;
    HCURSOR cursor = LoadCursorW(nullptr, IDC_ARROW);
    HWND hwnd = nullptr;
    std::deque<kova_win_event_c_t> queue;
    std::deque<std::string> dropped;
    std::vector<uint8_t> pixels;
    LONG canvas_width = 0, canvas_height = 0;
    uint32_t width = 0, height = 0;
    float scale = 1;
    bool pending = false, composing = false;
    int dark_override = -1;
    int backdrop_override = -1;
    bool borderless = false;
    bool tray_active = false;
    HICON tray_icon = nullptr;
    bool tray_icon_owned = false;
    std::wstring tray_tip;
    bool is_translucent() const { return backdrop_override >= 2; }
    void apply_appearance() const {
        // DWMWA_USE_IMMERSIVE_DARK_MODE (20), DWMWA_WINDOW_CORNER_PREFERENCE (33),
        // and DWMWA_SYSTEMBACKDROP_TYPE (38). Unsupported attributes fail harmlessly.
        if (dark_override >= 0)
            (void)DwmSetWindowAttribute(hwnd, 20, &dark_override, sizeof(BOOL));
        if (borderless) {
            constexpr int round_pref = 2; // DWMWCP_ROUND
            (void)DwmSetWindowAttribute(hwnd, 33, &round_pref, sizeof(round_pref));
        }
        if (backdrop_override >= 0)
            (void)DwmSetWindowAttribute(hwnd, 38, &backdrop_override, sizeof(int));
        const MARGINS m = is_translucent() ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 0, 0};
        (void)DwmExtendFrameIntoClientArea(hwnd, &m);
    }
    void fill_notify_icon_data(NOTIFYICONDATAW& nid, UINT flags) const {
        nid = {};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = flags;
        if (flags & NIF_MESSAGE) nid.uCallbackMessage = kTrayCallbackMsg;
        if (flags & NIF_ICON) nid.hIcon = tray_icon;
        if (flags & NIF_TIP) copy_tray_tooltip(nid.szTip, tray_tip);
    }
    void free_tray_icon() {
        if (tray_icon_owned && tray_icon) DestroyIcon(tray_icon);
        tray_icon = nullptr;
        tray_icon_owned = false;
    }
    bool restore_tray_icon() const {
        if (!tray_active || !hwnd) return false;
        NOTIFYICONDATAW nid{};
        fill_notify_icon_data(nid, NIF_MESSAGE | NIF_ICON | NIF_TIP);
        return Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    }
    void destroy_tray() {
        if (tray_active && hwnd) {
            NOTIFYICONDATAW nid{};
            fill_notify_icon_data(nid, 0);
            (void)Shell_NotifyIconW(NIM_DELETE, &nid);
        }
        tray_active = false;
        free_tray_icon();
        tray_tip.clear();
    }

    wchar_t high = 0;
    int wheel_x = 0, wheel_y = 0;
    uint32_t origin_x = 0, origin_y = 0;
    Dib frame;
    std::unique_ptr<Presenter> gpu;
    bool painted = false, software = false, reset_frame = true;
    POINT last_click{};
    DWORD last_time = 0;
    UINT last_button = UINT_MAX;
    UINT side_command = 0;
    LONG side_message_time = 0;

    ~kova_win_shell() {
        destroy_tray();
        gpu.reset();
        if (hwnd) DestroyWindow(hwnd);
    }

    void push(kova_win_event_c_t e) {
        if (!queue.empty() && queue.back().kind == e.kind &&
            (e.kind == KOVA_WIN_EV_MOUSE_MOVE || e.kind == KOVA_WIN_EV_RESIZE))
            queue.back() = e;
        else queue.push_back(e);
    }

    void resize() {
        RECT r{};
        if (!GetClientRect(hwnd, &r) || !r.right || !r.bottom || IsIconic(hwnd)) return;
        const float dpi_scale = GetDpiForWindow(hwnd) / 96.f;
        if (width == uint32_t(r.right) && height == uint32_t(r.bottom) && scale == dpi_scale) return;
        width = r.right;
        height = r.bottom;
        scale = dpi_scale;
        pending = true;
        kova_win_event_c_t e{KOVA_WIN_EV_RESIZE};
        e.width_px = width;
        e.height_px = height;
        e.scale = scale;
        push(e);
    }

    void text(uint32_t kind, std::string_view s, size_t cursor = 0) {
        do {
            kova_win_event_c_t e{kind};
            e.utf8_len = uint32_t(prefix(s, sizeof e.utf8_bytes));
            e.preedit_cursor = uint32_t(std::min<size_t>(cursor, e.utf8_len));
            if (e.utf8_len) memcpy(e.utf8_bytes, s.data(), e.utf8_len);
            push(e);
            s.remove_prefix(e.utf8_len);
        } while (!s.empty() && kind == KOVA_WIN_EV_TEXT);
    }


    bool compose(RECT& dirty) {
        const LONG w = LONG(width), h = LONG(height);
        if (!w || !h) return false;
        if (frame.width != w || frame.height != h || reset_frame)
            dirty = {0, 0, w, h};
        if (!frame.ensure(w, h)) return false;
        GdiFlush();

        for (LONG row = dirty.top; row < dirty.bottom; ++row) {
            auto dst = frame.data + size_t(row)*w*4;
            LONG count = row < canvas_height ? std::min(w, canvas_width) : 0;
            if (count) memcpy(dst, pixels.data() + size_t(row)*canvas_width*4, count*4);
            if (count < w) memset(dst + count*4, 0, (w-count)*4);
        }

        return true;
    }

    bool paint(HDC dc, RECT dirty) {
        RECT requested = dirty;
        if (!dc || !compose(dirty)) return false;
        reset_frame = false;
        if (!software && !gpu) {
            gpu.reset(new (std::nothrow) Presenter);
            if (!gpu || !gpu->init(hwnd, width, height, is_translucent())) {
                gpu.reset();
                software = true;
            }
        }
        if (gpu && gpu->present(frame, dirty)) return true;
        // BeginPaint clips the single blit to the actual update region. On
        // device loss populate the whole underlying DC before dropping the visual.
        HDC fallback = (gpu || !EqualRect(&requested, &dirty)) ? GetDC(hwnd) : nullptr;
        bool ok = BitBlt(fallback ? fallback : dc, 0, 0, width, height, frame.dc, 0, 0, SRCCOPY);
        if (fallback) ReleaseDC(hwnd, fallback);
        gpu.reset();
        software = true;
        return ok;
    }
    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<kova_win_shell*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self) return DefWindowProcW(h, msg, wp, lp);
        if (msg == WM_NCDESTROY) {
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            self->hwnd = nullptr;
            return DefWindowProcW(h, msg, wp, lp);
        }
        try { return self->dispatch(msg, wp, lp); }
        catch (...) { return msg == WM_DROPFILES ? 0 : DefWindowProcW(h, msg, wp, lp); }
    }

    LRESULT dispatch(UINT msg, WPARAM wp, LPARAM lp) {
        if (tray_active && msg != 0 && msg == taskbar_created_msg()) {
            restore_tray_icon();
            return 0;
        }
        kova_win_event_c_t e{};
        switch (msg) {
        case WM_NCCALCSIZE:
            if (borderless && wp == TRUE) return 0;
            break;
        case WM_ACTIVATE:
            if (borderless && LOWORD(wp) == WA_INACTIVE) {
                if (queue.empty() || queue.back().kind != KOVA_WIN_EV_FOCUS || queue.back().key_code != 0) {
                    kova_win_event_c_t fe{};
                    fe.kind = KOVA_WIN_EV_FOCUS;
                    fe.key_code = 0;
                    push(fe);
                }
                return 0;
            }
            break;
        case kTrayCallbackMsg: {
            const UINT ev_msg = LOWORD(lp);
            if (ev_msg == WM_LBUTTONUP) e.kind = KOVA_WIN_EV_TRAY_CLICK;
            else if (ev_msg == WM_RBUTTONUP || ev_msg == WM_CONTEXTMENU) e.kind = KOVA_WIN_EV_TRAY_RCLICK;
            else if (ev_msg == WM_LBUTTONDBLCLK) e.kind = KOVA_WIN_EV_TRAY_DBLCLICK;
            else return 0;
            POINT pt{};
            if (GetCursorPos(&pt)) {
                e.delta_x = pt.x;
                e.delta_y = pt.y;
            }
            e.mods = mods();
            push(e);
            return 0;
        }
        case WM_SETTINGCHANGE:
            if (wp != SPI_SETCLIENTAREAANIMATION && wp != SPI_GETCLIENTAREAANIMATION &&
                wp != SPI_SETHIGHCONTRAST && wp != SPI_GETHIGHCONTRAST &&
                (!lp || _wcsicmp(reinterpret_cast<LPCWSTR>(lp), L"ImmersiveColorSet"))) break;
            [[fallthrough]];
        case WM_DWMCOLORIZATIONCOLORCHANGED:
            if (std::none_of(queue.begin(), queue.end(), [](const auto& item) {
                    return item.kind == KOVA_WIN_EV_THEME_CHANGE;
                })) push({KOVA_WIN_EV_THEME_CHANGE});
            return 0;
        case WM_DROPFILES: {
            struct Drop {
                HDROP handle;
                ~Drop() { DragFinish(handle); }
            } drop{reinterpret_cast<HDROP>(wp)};
            if (!drop.handle) return 0;
            POINT point{};
            DragQueryPoint(drop.handle, &point);
            e.kind = KOVA_WIN_EV_DROP_FILES;
            e.mouse_x = point.x / scale;
            e.mouse_y = point.y / scale;
            e.mods = mods();
            const UINT count = DragQueryFileW(drop.handle, UINT_MAX, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT n = DragQueryFileW(drop.handle, i, nullptr, 0);
                if (!n || n > INT_MAX) continue;
                std::wstring path(n + 1, 0);
                if (DragQueryFileW(drop.handle, i, path.data(), n + 1) != n) continue;
                path.resize(n);
                auto bytes = utf8(path);
                if (bytes.empty()) continue;
                dropped.push_back(std::move(bytes));
                try { push(e); }
                catch (...) { dropped.pop_back(); return 0; }
            }
            return 0;
        }
        case kWakeMsg: return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            auto dc = BeginPaint(hwnd, &ps);
            painted = IsRectEmpty(&ps.rcPaint) || paint(dc, ps.rcPaint);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_PRINTCLIENT: {
            RECT all{0, 0, LONG(width), LONG(height)};
            if (wp && compose(all))
                BitBlt(reinterpret_cast<HDC>(wp), 0, 0, width, height, frame.dc, 0, 0, SRCCOPY);
            return 0;
        }
        case WM_DPICHANGED: {
            auto r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right-r->left, r->bottom-r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            apply_appearance();
            resize();
            return 0;
        }
        case WM_SIZE: resize(); return 0;
        case WM_CLOSE: push({KOVA_WIN_EV_CLOSE}); return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) { SetCursor(cursor); return TRUE; }
            break;
        case WM_MOUSELEAVE:
            tracking = false;
            e.kind = KOVA_WIN_EV_MOUSE_LEAVE;
            break;
        case WM_SETFOCUS: case WM_KILLFOCUS:
            e.kind = KOVA_WIN_EV_FOCUS;
            e.key_code = msg == WM_SETFOCUS;
            if (!e.key_code) {
                high = 0;
                if (composing) text(KOVA_WIN_EV_IME_PREEDIT, {});
                composing = false;
            }
            break;
        case WM_APPCOMMAND:
            // Some drivers also send a mouse command for the same X-button message.
            // Keep standalone mouse commands (including remapped buttons) usable.
            if (GET_DEVICE_LPARAM(lp) == FAPPCOMMAND_MOUSE && side_command &&
                GET_APPCOMMAND_LPARAM(lp) == side_command && GetMessageTime() == side_message_time) {
                side_command = 0;
                return TRUE;
            }
            switch (GET_APPCOMMAND_LPARAM(lp)) {
            case APPCOMMAND_BROWSER_BACKWARD: e.key_code = KOVA_WIN_VKEY_BROWSER_BACK; break;
            case APPCOMMAND_BROWSER_FORWARD: e.key_code = KOVA_WIN_VKEY_BROWSER_FORWARD; break;
            case APPCOMMAND_BROWSER_REFRESH: e.key_code = KOVA_WIN_VKEY_BROWSER_REFRESH; break;
            case APPCOMMAND_BROWSER_SEARCH: e.key_code = KOVA_WIN_VKEY_BROWSER_SEARCH; break;
            case APPCOMMAND_BROWSER_HOME: e.key_code = KOVA_WIN_VKEY_BROWSER_HOME; break;
            case APPCOMMAND_MEDIA_PLAY_PAUSE: e.key_code = KOVA_WIN_VKEY_MEDIA_PLAY_PAUSE; break;
            case APPCOMMAND_MEDIA_NEXTTRACK: e.key_code = KOVA_WIN_VKEY_MEDIA_NEXT_TRACK; break;
            case APPCOMMAND_MEDIA_PREVIOUSTRACK: e.key_code = KOVA_WIN_VKEY_MEDIA_PREV_TRACK; break;
            default: return DefWindowProcW(hwnd, msg, wp, lp);
            }
            e.kind = KOVA_WIN_EV_KEYDOWN;
            break;
        case WM_KEYDOWN: case WM_SYSKEYDOWN: {
            if (wp == VK_PROCESSKEY || wp == VK_PACKET) return 0;
            const uint32_t m = mods();
            e.key_code = key(UINT(wp));
            const bool has_mod = (m & (KOVA_WIN_MOD_CTRL | KOVA_WIN_MOD_ALT | KOVA_WIN_MOD_SUPER)) != 0;
            if (!composing && e.key_code && (e.key_code >= 0x110000 || has_mod))
                e.kind = KOVA_WIN_EV_KEYDOWN;
            break;
        }
        case WM_CHAR: {
            const uint32_t m = mods();
            if ((m & KOVA_WIN_MOD_CTRL) && !(m & KOVA_WIN_MOD_ALT)) { high = 0; return 0; }
            wchar_t c = wchar_t(wp);
            if (IS_HIGH_SURROGATE(c)) { high = c; return 0; }
            wchar_t pair[] = {high, c};
            if (c >= 32 && c != 127)
                text(KOVA_WIN_EV_TEXT, utf8(high && IS_LOW_SURROGATE(c) ?
                    std::wstring_view(pair, 2) : std::wstring_view(&c, 1)));
            high = 0;
            return 0;
        }
        case WM_IME_CHAR: return 0;
        case WM_IME_STARTCOMPOSITION: composing = true; return 0;
        case WM_IME_ENDCOMPOSITION:
            composing = false;
            text(KOVA_WIN_EV_IME_PREEDIT, {});
            return 0;
        case WM_IME_COMPOSITION: {
            Ime ime{hwnd};
            if (!ime.ctx) break;
            if (lp & GCS_RESULTSTR) {
                text(KOVA_WIN_EV_IME_PREEDIT, {});
                auto result = utf8(ime.read(GCS_RESULTSTR));
                if (!result.empty()) text(KOVA_WIN_EV_TEXT, result);
            }
            if (lp & (GCS_COMPSTR | GCS_CURSORPOS)) {
                auto s = ime.read(GCS_COMPSTR);
                auto pos = ImmGetCompositionStringW(ime.ctx, GCS_CURSORPOS, nullptr, 0);
                text(KOVA_WIN_EV_IME_PREEDIT, utf8(s), ime_cursor_utf8(s, pos));
            }
            return 0;
        }
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: {
            e.kind = KOVA_WIN_EV_WHEEL;
            auto& residual = msg == WM_MOUSEWHEEL ? wheel_y : wheel_x;
            residual += GET_WHEEL_DELTA_WPARAM(wp);
            if (abs(residual) < WHEEL_DELTA) return 0;
            (msg == WM_MOUSEWHEEL ? e.delta_y : e.delta_x) = residual / WHEEL_DELTA;
            residual %= WHEEL_DELTA;
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            e.mouse_x = p.x / scale;
            e.mouse_y = p.y / scale;
            break;
        }
        case WM_XBUTTONDOWN: case WM_XBUTTONUP:
        case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
        case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_MOUSEMOVE: {
            POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            e.mouse_x = p.x / scale;
            e.mouse_y = p.y / scale;
            bool side = msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP;
            if (side) {
                unsigned mask = GET_XBUTTON_WPARAM(wp);
                if (!std::has_single_bit(mask)) return DefWindowProcW(hwnd, msg, wp, lp);
                e.mouse_button = KOVA_WIN_MOUSE_X1 + std::countr_zero(mask);
                side_command = mask == XBUTTON1 ? APPCOMMAND_BROWSER_BACKWARD :
                               mask == XBUTTON2 ? APPCOMMAND_BROWSER_FORWARD : 0;
                side_message_time = GetMessageTime();
            } else {
                e.mouse_button = msg >= WM_MBUTTONDOWN ? KOVA_WIN_MOUSE_MIDDLE :
                                 msg >= WM_RBUTTONDOWN ? KOVA_WIN_MOUSE_RIGHT : KOVA_WIN_MOUSE_LEFT;
            }
            if (msg == WM_MOUSEMOVE) {
                if (!tracking) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    tracking = TrackMouseEvent(&tme);
                }
                e.kind = KOVA_WIN_EV_MOUSE_MOVE;
            } else if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                       msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN) {
                e.kind = KOVA_WIN_EV_MOUSE_DOWN;
                auto now = GetTickCount();
                bool twice = last_button == e.mouse_button && now-last_time <= GetDoubleClickTime() &&
                    abs(p.x-last_click.x)*2 <= GetSystemMetrics(SM_CXDOUBLECLK) &&
                    abs(p.y-last_click.y)*2 <= GetSystemMetrics(SM_CYDOUBLECLK);
                e.click_count = twice ? 2 : 1;
                last_button = twice ? UINT_MAX : e.mouse_button;
                last_time = now;
                last_click = p;
                SetCapture(hwnd);
            } else {
                e.kind = KOVA_WIN_EV_MOUSE_UP;
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            break;
        }
        }
        if (e.kind) { e.mods = mods(); push(e); }
        // DefWindowProc synthesizes WM_APPCOMMAND for X buttons and extended keys.
        if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP || msg == WM_APPCOMMAND) return TRUE;
        if (e.key_code >= KOVA_WIN_VKEY_BROWSER_BACK && e.key_code <= KOVA_WIN_VKEY_MEDIA_PREV_TRACK)
            return 0;
        if (msg == WM_SYSKEYDOWN && e.kind && wp != VK_F4) return 0;
        if (e.kind == KOVA_WIN_EV_WHEEL) return 0;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

bool kova_win_supported() { return true; }

bool kova_win_system_dark_mode() {
    DWORD light = 1, size = sizeof(light);
    return RegGetValueW(HKEY_CURRENT_USER,
        LR"(Software\Microsoft\Windows\CurrentVersion\Themes\Personalize)",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && !light;
}

bool kova_win_system_reduced_motion() {
    BOOL animate = TRUE;
    return SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0) && !animate;
}

uint32_t kova_win_system_accent_rgba() {
    DWORD argb;
    BOOL opaque;
    return SUCCEEDED(DwmGetColorizationColor(&argb, &opaque)) ? (argb << 8) | 255u : 0x3B82F6FFu;
}

uint32_t kova_win_refresh_rate_hz(kova_win_shell_t* win) {
    if (!win || !win->hwnd) return 60;
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (GetMonitorInfoW(MonitorFromWindow(win->hwnd, MONITOR_DEFAULTTONEAREST), &info) &&
        EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
        return mode.dmDisplayFrequency;
    return 60;
}

bool kova_win_wait_vblank(kova_win_shell_t* win) {
    BOOL enabled = FALSE;
    return win && win->hwnd && !IsIconic(win->hwnd) &&
           SUCCEEDED(DwmIsCompositionEnabled(&enabled)) && enabled && SUCCEEDED(DwmFlush());
}

bool kova_win_uses_kova_ui_host() { return false; }

static kova_win_shell_t* create_window_impl(kova_win_shell_t* owner, const uint8_t* title,
                                            size_t len, uint32_t w, uint32_t h,
                                            uint32_t popup_flags) try {
    if (!w || !h || w > 16384 || h > 16384 || (!title && len)) return nullptr;
    auto s = std::make_unique<kova_win_shell>();
    const bool borderless = (popup_flags & KOVA_WIN_POPUP_BORDERLESS) != 0;
    const bool toolwindow = (popup_flags & KOVA_WIN_POPUP_TOOLWINDOW) != 0;
    const bool start_hidden = (popup_flags & KOVA_WIN_POPUP_START_HIDDEN) != 0;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = kova_win_shell::proc;
    wc.lpszClassName = borderless ? L"Kova.WindowShell.Borderless" : L"Kova.WindowShell";
    if (borderless) wc.style = CS_DROPSHADOW;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    auto caption = wide(title, len);
    HWND parent = (owner && owner->hwnd && (popup_flags & KOVA_WIN_POPUP_OWNED)) ? owner->hwnd : nullptr;
    DWORD style = borderless ? (WS_POPUP | WS_CLIPCHILDREN) : WS_OVERLAPPEDWINDOW;
    DWORD ex_style = ((popup_flags & KOVA_WIN_POPUP_TOPMOST) ? WS_EX_TOPMOST : 0) |
                     (toolwindow ? WS_EX_TOOLWINDOW : 0);
    s->borderless = borderless;
    s->hwnd = CreateWindowExW(ex_style, wc.lpszClassName, caption.c_str(), style,
        CW_USEDEFAULT, CW_USEDEFAULT, int(w), int(h), parent, nullptr, wc.hInstance, nullptr);
    if (!s->hwnd) return nullptr;
    SetWindowLongPtrW(s->hwnd, GWLP_USERDATA, LONG_PTR(s.get()));
    DragAcceptFiles(s->hwnd, TRUE);
    if (borderless) s->apply_appearance();
    // Include the non-client frame at the actual monitor DPI and clamp to monitor work area.
    RECT r{}, c{};
    GetWindowRect(s->hwnd, &r);
    GetClientRect(s->hwnd, &c);
    LONG win_w = r.right - r.left - c.right + LONG(w);
    LONG win_h = r.bottom - r.top - c.bottom + LONG(h);
    LONG win_x = r.left;
    LONG win_y = r.top;
    UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE;
    MONITORINFO mi{sizeof(mi)};
    HMONITOR mon = (owner && owner->hwnd)
        ? MonitorFromWindow(owner->hwnd, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint({r.left, r.top}, MONITOR_DEFAULTTONEAREST);
    const bool has_mon = GetMonitorInfoW(mon, &mi) != FALSE;
    if (has_mon) {
        const LONG work_w = mi.rcWork.right - mi.rcWork.left;
        const LONG work_h = mi.rcWork.bottom - mi.rcWork.top;
        if (work_w > 0 && win_w > work_w) win_w = work_w;
        if (work_h > 0 && win_h > work_h) win_h = work_h;
    }
    if (owner && owner->hwnd) {
        RECT owner_r{};
        if (GetWindowRect(owner->hwnd, &owner_r)) {
            win_x = owner_r.left + ((owner_r.right - owner_r.left) - win_w) / 2;
            win_y = owner_r.top + ((owner_r.bottom - owner_r.top) - win_h) / 2;
        }
    }
    if (has_mon) {
        if (win_x + win_w > mi.rcWork.right) win_x = mi.rcWork.right - win_w;
        if (win_y + win_h > mi.rcWork.bottom) win_y = mi.rcWork.bottom - win_h;
        if (win_x < mi.rcWork.left) win_x = mi.rcWork.left;
        if (win_y < mi.rcWork.top) win_y = mi.rcWork.top;
    }
    if (win_x != r.left || win_y != r.top) flags &= ~SWP_NOMOVE;
    SetWindowPos(s->hwnd, nullptr, win_x, win_y, int(win_w), int(win_h), flags);
    s->resize();
    if (!start_hidden) ShowWindow(s->hwnd, SW_SHOW);
    return s.release();
} catch (...) { return nullptr; }

kova_win_shell_t* kova_win_create(const uint8_t* title, size_t len, uint32_t w, uint32_t h) {
    return create_window_impl(nullptr, title, len, w, h, 0);
}

kova_win_shell_t* kova_win_create_owned(kova_win_shell_t* owner, const uint8_t* title, size_t len,
                                        uint32_t w, uint32_t h, uint32_t flags) {
    return create_window_impl(owner, title, len, w, h, flags);
}

void kova_win_focus(kova_win_shell_t* s) {
    if (!s || !s->hwnd) return;
    if (IsIconic(s->hwnd)) ShowWindow(s->hwnd, SW_RESTORE);
    BringWindowToTop(s->hwnd);
    SetForegroundWindow(s->hwnd);
}

void kova_win_set_topmost(kova_win_shell_t* s, bool topmost) {
    if (!s || !s->hwnd) return;
    SetWindowPos(s->hwnd, topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void kova_win_set_visible(kova_win_shell_t* s, bool visible) {
    if (!s || !s->hwnd) return;
    if (visible) {
        ShowWindow(s->hwnd, SW_SHOW);
        if (s->borderless) {
            BringWindowToTop(s->hwnd);
            SetForegroundWindow(s->hwnd);
            SetFocus(s->hwnd);
        }
        InvalidateRect(s->hwnd, nullptr, FALSE);
    } else {
        ShowWindow(s->hwnd, SW_HIDE);
    }
}

bool kova_win_is_visible(const kova_win_shell_t* s) {
    return s && s->hwnd && IsWindowVisible(s->hwnd) != FALSE;
}

void kova_win_set_pos(kova_win_shell_t* s, int32_t x_px, int32_t y_px) {
    if (!s || !s->hwnd) return;
    SetWindowPos(s->hwnd, nullptr, x_px, y_px, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

bool kova_win_get_work_area(kova_win_shell_t* s, int32_t* out_x, int32_t* out_y,
                            int32_t* out_w, int32_t* out_h) {
    if (!out_x && !out_y && !out_w && !out_h) return false;
    HMONITOR mon = (s && s->hwnd)
        ? MonitorFromWindow(s->hwnd, MONITOR_DEFAULTTONEAREST)
        : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi)) return false;
    if (out_x) *out_x = mi.rcWork.left;
    if (out_y) *out_y = mi.rcWork.top;
    if (out_w) *out_w = mi.rcWork.right - mi.rcWork.left;
    if (out_h) *out_h = mi.rcWork.bottom - mi.rcWork.top;
    return true;
}

bool kova_win_tray_create(kova_win_shell_t* owner, const uint8_t* tooltip_utf8, size_t tooltip_len,
                          const uint8_t* icon_rgba, uint32_t icon_w, uint32_t icon_h) try {
    if (!owner || !owner->hwnd || (!tooltip_utf8 && tooltip_len)) return false;
    HICON next_icon = nullptr;
    bool next_owned = false;
    if (icon_rgba && icon_w > 0 && icon_h > 0) {
        next_icon = create_hicon_from_rgba(icon_rgba, icon_w, icon_h);
        if (!next_icon) return false;
        next_owned = true;
    } else {
        next_icon = LoadIconW(nullptr, IDI_APPLICATION);
    }
    auto next_tip = wide(tooltip_utf8, tooltip_len);
    const bool already_active = owner->tray_active;
    HICON prev_icon = owner->tray_icon;
    const bool prev_owned = owner->tray_icon_owned;
    std::wstring prev_tip = owner->tray_tip;

    owner->tray_icon = next_icon;
    owner->tray_icon_owned = next_owned;
    owner->tray_tip = std::move(next_tip);

    NOTIFYICONDATAW nid{};
    owner->fill_notify_icon_data(nid, NIF_MESSAGE | NIF_ICON | NIF_TIP);
    const BOOL ok = Shell_NotifyIconW(already_active ? NIM_MODIFY : NIM_ADD, &nid);
    if (!ok) {
        if (next_owned && next_icon) DestroyIcon(next_icon);
        owner->tray_icon = prev_icon;
        owner->tray_icon_owned = prev_owned;
        owner->tray_tip = std::move(prev_tip);
        return false;
    }
    if (prev_owned && prev_icon) DestroyIcon(prev_icon);
    owner->tray_active = true;
    return true;
} catch (...) { return false; }

bool kova_win_tray_set_tooltip(kova_win_shell_t* owner, const uint8_t* tooltip_utf8, size_t tooltip_len) try {
    if (!owner || !owner->hwnd || !owner->tray_active || (!tooltip_utf8 && tooltip_len)) return false;
    auto next_tip = wide(tooltip_utf8, tooltip_len);
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner->hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_TIP;
    copy_tray_tooltip(nid.szTip, next_tip);
    if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) return false;
    owner->tray_tip = std::move(next_tip);
    return true;
} catch (...) { return false; }

bool kova_win_tray_set_icon_rgba(kova_win_shell_t* owner, const uint8_t* icon_rgba,
                                 uint32_t icon_w, uint32_t icon_h) try {
    if (!owner || !owner->hwnd || !owner->tray_active || !icon_rgba || !icon_w || !icon_h) return false;
    HICON next_icon = create_hicon_from_rgba(icon_rgba, icon_w, icon_h);
    if (!next_icon) return false;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = owner->hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_ICON;
    nid.hIcon = next_icon;
    if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        DestroyIcon(next_icon);
        return false;
    }
    owner->free_tray_icon();
    owner->tray_icon = next_icon;
    owner->tray_icon_owned = true;
    return true;
} catch (...) { return false; }

bool kova_win_tray_get_anchor_rect(kova_win_shell_t* owner, int32_t* out_x, int32_t* out_y,
                                   int32_t* out_w, int32_t* out_h) {
    if (!owner || !owner->hwnd) return false;
    int32_t ax = 0, ay = 0, aw = 0, ah = 0;
    bool ok = false;
    if (owner->tray_active) {
        NOTIFYICONIDENTIFIER nii{};
        nii.cbSize = sizeof(nii);
        nii.hWnd = owner->hwnd;
        nii.uID = kTrayIconId;
        RECT rc{};
        if (SUCCEEDED(Shell_NotifyIconGetRect(&nii, &rc)) && rc.right > rc.left && rc.bottom > rc.top) {
            ax = rc.left;
            ay = rc.top;
            aw = rc.right - rc.left;
            ah = rc.bottom - rc.top;
            ok = true;
        }
    }
    if (!ok) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        HMONITOR mon = MonitorFromWindow(owner->hwnd, MONITOR_DEFAULTTONEAREST);
        const bool has_mon = mon && GetMonitorInfoW(mon, &mi);
        POINT pt{};
        if (GetCursorPos(&pt) && (!has_mon || PtInRect(&mi.rcMonitor, pt))) {
            ax = pt.x;
            ay = pt.y;
            aw = 1;
            ah = 1;
            ok = true;
        } else if (has_mon) {
            ax = mi.rcWork.right - 24;
            ay = mi.rcWork.bottom;
            aw = 24;
            ah = 1;
            ok = true;
        }
    }
    if (!ok) return false;
    if (out_x) *out_x = ax;
    if (out_y) *out_y = ay;
    if (out_w) *out_w = aw;
    if (out_h) *out_h = ah;
    return true;
}

void kova_win_tray_destroy(kova_win_shell_t* owner) {
    if (!owner) return;
    owner->destroy_tray();
}

bool kova_win_has_events(const kova_win_shell_t* s) {
    return s && (!s->queue.empty() || s->pending || !s->dropped.empty());
}

void kova_win_destroy(kova_win_shell_t* s) { delete s; }

void kova_win_set_title(kova_win_shell_t* s, const uint8_t* title, size_t len) try {
    if (s && (title || !len)) SetWindowTextW(s->hwnd, wide(title, len).c_str());
} catch (...) {}

void kova_win_set_backdrop(kova_win_shell_t* s, uint32_t kind) {
    constexpr int materials[] = {1, 2, 4, 3}; // DWMSBT_NONE, MAINWINDOW, TABBEDWINDOW, TRANSIENTWINDOW
    if (!s || kind >= std::size(materials)) return;
    const bool was_translucent = s->is_translucent();
    s->backdrop_override = materials[kind];
    s->apply_appearance();
    if (was_translucent != s->is_translucent()) {
        s->gpu.reset();
        s->reset_frame = true;
        InvalidateRect(s->hwnd, nullptr, FALSE);
    }
}

void kova_win_set_appearance(kova_win_shell_t* s, bool dark, uint32_t kind) {
    if (!s || kind > KOVA_WIN_BACKDROP_ACRYLIC) return;
    s->dark_override = dark;
    kova_win_set_backdrop(s, kind);
}

size_t kova_win_poll_dropped_file(kova_win_shell_t* s, uint8_t* out, size_t cap) {
    if (!s || s->dropped.empty()) return 0;
    const auto& path = s->dropped.front();
    const size_t n = path.size();
    if (out && cap >= n) {
        std::memcpy(out, path.data(), n);
        s->dropped.pop_front();
    }
    return n;
}

void kova_win_sync_generic_chrome(kova_win_shell_t* s, float w, float h, bool dark,
                                  const uint8_t* title, size_t len) try {
    if (!s || (!title && len) || len > INT_MAX || !(w > 0 && h > 0) ||
        !std::isfinite(w) || !std::isfinite(h)) return;
    s->dark_override = dark;
    s->apply_appearance();
    InvalidateRect(s->hwnd, nullptr, FALSE);
    kova_win_set_title(s, title, len);
} catch (...) {}

// A framebuffer HWND has no retained scene.
uint32_t kova_win_host_scene_node_count(const kova_win_shell_t*) { return 0; }

void kova_win_set_cursor(kova_win_shell_t* s, uint32_t kind) {
    if (!s) return;
    const LPCWSTR ids[] = {IDC_ARROW, IDC_HAND, IDC_IBEAM, IDC_SIZEWE, IDC_SIZENS, IDC_SIZEALL, IDC_NO};
    s->cursor = LoadCursorW(nullptr, ids[kind < std::size(ids) ? kind : 0]);
    POINT pt{};
    RECT client{};
    if (GetCursorPos(&pt) && WindowFromPoint(pt) == s->hwnd && ScreenToClient(s->hwnd, &pt) &&
        GetClientRect(s->hwnd, &client) && PtInRect(&client, pt)) SetCursor(s->cursor);
}

void shell_release_drag_capture(kova_win_shell_t* win) {
    if (GetCapture() == win->hwnd) ReleaseCapture();
}

bool kova_win_wake(kova_win_shell_t* s) {
    return s && PostMessageW(s->hwnd, kWakeMsg, 0, 0);
}

bool kova_win_wait_events(kova_win_shell_t* s, uint32_t ms) try {
    if (!s) return false;
    if (s->queue.empty() && ms)
        MsgWaitForMultipleObjectsEx(0, nullptr, ms, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    MSG message{};
    unsigned count = 0;
    while (count < 256 && PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        ++count;
        if (message.message == WM_QUIT) { s->push({KOVA_WIN_EV_CLOSE}); break; }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return count || !s->queue.empty();
} catch (...) { return false; }

bool kova_win_poll_event(kova_win_shell_t* s, kova_win_event_c_t* out) {
    if (!s || !out || s->queue.empty()) return false;
    *out = s->queue.front();
    s->queue.pop_front();
    return true;
}

bool kova_win_poll_resize(kova_win_shell_t* s, uint32_t* w, uint32_t* h, float* scale) {
    if (!s || !s->pending) return false;
    if (w) *w = s->width;
    if (h) *h = s->height;
    if (scale) *scale = s->scale;
    s->pending = false;
    return true;
}

static void rgba_to_pbgra_rows(const uint8_t* src, size_t ss, uint8_t* dst, size_t ds,
                               uint32_t width, uint32_t rows) {
    if (!src || !dst || !width || !rows || uint64_t(width)*4 > SIZE_MAX ||
        ss < size_t(width)*4 || ds < size_t(width)*4 ||
        ss > SIZE_MAX / rows || ds > SIZE_MAX / rows) return;
    auto pm = [](uint32_t c, uint32_t a) -> uint8_t {
        uint32_t t = c * a + 128u;
        return uint8_t((t + (t >> 8)) >> 8);
    };
    for (size_t y = 0; y < rows; ++y) {
        auto* d = dst + y * ds;
        auto* s = src + y * ss;
        for (size_t x = 0; x < size_t(width) * 4; x += 4) {
            const uint32_t a = s[x + 3];
            if (a == 255u) {
                const uint8_t r = s[x];
                d[x] = s[x + 2];
                d[x + 1] = s[x + 1];
                d[x + 2] = r;
                d[x + 3] = 255u;
            } else if (a == 0u) {
                d[x] = d[x + 1] = d[x + 2] = d[x + 3] = 0u;
            } else {
                const uint32_t r = s[x], g = s[x + 1], b = s[x + 2];
                d[x] = pm(b, a);
                d[x + 1] = pm(g, a);
                d[x + 2] = pm(r, a);
                d[x + 3] = uint8_t(a);
            }
        }
    }
}

bool kova_win_present_subrect_dirty(kova_win_shell_t* s, const uint8_t* pixels, uint32_t fw,
    uint32_t fh, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t start, uint32_t end) try {
    if (!s || !pixels || !w || !h || fw > 16384 || fh > 16384 ||
        x > fw || y > fh || w > fw-x || h > fh-y) return false;

    if (s->canvas_width != LONG(w) || s->canvas_height != LONG(h) || s->origin_x != x || s->origin_y != y) {
        s->pixels.resize(size_t(w)*h*4);
        s->reset_frame = true;
        s->origin_x = x;
        s->origin_y = y;
        s->canvas_width = LONG(w);
        s->canvas_height = LONG(h);
        start = y;
        end = y+h;
    }
    start = std::max(start, y);
    end = std::min(end, y+h);
    if (end <= start) { start = y; end = y+h; }
    if (s->is_translucent())
        rgba_to_pbgra_rows(pixels + (size_t(start)*fw+x)*4, fw*4,
            s->pixels.data() + size_t(start-y)*w*4, w*4, w, end-start);
    else
        kova_win_rgba_to_bgra_rows(pixels + (size_t(start)*fw+x)*4, fw*4,
            s->pixels.data() + size_t(start-y)*w*4, w*4, w, end-start);
    RECT dirty{0, LONG(start-y), LONG(w), LONG(end-y)};
    if (s->reset_frame) dirty = {0, 0, LONG(s->width), LONG(s->height)};
    if (dirty.top >= LONG(s->height)) return true;
    // Minimized windows retain the backing pixels until the next exposed paint.
    if (IsIconic(s->hwnd)) return true;
    s->painted = false;
    return RedrawWindow(s->hwnd, &dirty, nullptr, RDW_INVALIDATE | RDW_UPDATENOW) && s->painted;
} catch (...) { return false; }

void kova_win_set_ime_caret_rect(kova_win_shell_t* s, float x, float y, float w, float h) {
    if (!s) return;
    Ime ime{s->hwnd};
    if (!ime.ctx) return;
    RECT rect{LONG(x*s->scale), LONG(y*s->scale), LONG((x+w)*s->scale), LONG((y+h)*s->scale)};
    COMPOSITIONFORM comp{CFS_POINT, {rect.left, rect.top}};
    CANDIDATEFORM cand{0, CFS_EXCLUDE, {rect.left, rect.bottom}, rect};
    ImmSetCompositionWindow(ime.ctx, &comp);
    ImmSetCandidateWindow(ime.ctx, &cand);
}

namespace {
UINT rich_format(int kind) {
    if (!kind) return CF_UNICODETEXT;
    if (kind == 1) return RegisterClipboardFormatW(L"HTML Format");
    return kind == 2 ? RegisterClipboardFormatW(L"Csv") : 0;
}

std::string frame_html(std::string_view fragment) {
    constexpr std::string_view prefix = "<html><body><!--StartFragment-->";
    constexpr std::string_view suffix = "<!--EndFragment--></body></html>";
    constexpr char fmt[] = "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\n"
                           "StartFragment:%010zu\r\nEndFragment:%010zu\r\n";
    char header[160];
    size_t html = std::snprintf(header,sizeof(header),fmt,size_t{},size_t{},size_t{},size_t{});
    size_t start = html + prefix.size(), end = start + fragment.size();
    std::snprintf(header,sizeof(header),fmt,html,end+suffix.size(),start,end);
    return std::string(header).append(prefix).append(fragment).append(suffix);
}

bool extract_fragment(std::string_view& data) {
    auto field = [&](std::string_view name, size_t& value) {
        auto p = data.find(name);
        if (p == data.npos || (p && data[p-1] != '\n' && data[p-1] != '\r')) return false;
        p += name.size();
        while (p < data.size() && data[p] == ' ') ++p;
        auto end = data.data()+data.size();
        auto result = std::from_chars(data.data()+p,end,value);
        return result.ec == std::errc{} && result.ptr != end && (*result.ptr == '\r' || *result.ptr == '\n');
    };
    size_t start, end;
    if (!field("StartFragment:",start) || !field("EndFragment:",end) ||
        start > end || end > data.size()) return false;
    data = data.substr(start,end-start);
    return true;
}

struct ClipboardBlock {
    HGLOBAL mem = nullptr;
    ~ClipboardBlock() { if (mem) GlobalFree(mem); }
    bool prepare(const void* data, size_t bytes) {
        mem = GlobalAlloc(GMEM_MOVEABLE,bytes);
        auto dst = mem ? GlobalLock(mem) : nullptr;
        if (!dst) return false;
        memcpy(dst,data,bytes);
        GlobalUnlock(mem);
        return true;
    }
};
}

int32_t kova_win_clipboard_set_rich(const char* plain, size_t pn, const char* html, size_t hn,
                                    const char* csv, size_t cn) try {
    auto valid = [](const char* p, size_t n) {
        return !n || (p && n <= INT_MAX && !memchr(p,0,n) &&
            MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,p,int(n),nullptr,0));
    };
    if (!valid(plain,pn) || !valid(html,hn) || !valid(csv,cn)) return 0;
    auto text = wide(reinterpret_cast<const uint8_t*>(plain),pn);
    auto framed = frame_html({html ? html : "",hn});
    std::string table(csv ? csv : "",cn);
    ClipboardBlock blocks[3];
    UINT formats[]{rich_format(0),rich_format(1),rich_format(2)};
    if (!formats[1] || !formats[2] || !blocks[0].prepare(text.c_str(),(text.size()+1)*sizeof(wchar_t)) ||
        !blocks[1].prepare(framed.c_str(),framed.size()+1) || !blocks[2].prepare(table.c_str(),cn+1)) return 0;
    HWND owner = CreateWindowExW(0,L"STATIC",nullptr,0,0,0,0,0,HWND_MESSAGE,nullptr,GetModuleHandleW(nullptr),nullptr);
    if (!owner) return 0;
    bool ok = false;
    if (OpenClipboard(owner)) {
        ok = EmptyClipboard() != FALSE;
        for (int i = 0; ok && i < 3; ++i) {
            ok = SetClipboardData(formats[i],blocks[i].mem) != nullptr;
            if (ok) blocks[i].mem = nullptr;
        }
        CloseClipboard();
    }
    DestroyWindow(owner);
    return ok;
} catch (...) { return 0; }

int32_t kova_win_clipboard_get_format(int32_t kind, char* out, size_t cap, size_t* len) try {
    if (!len) return 0;
    *len = 0;
    UINT format = rich_format(kind);
    if (!format || !OpenClipboard(nullptr)) return 0;
    struct Close { ~Close() { CloseClipboard(); } } close;
    auto mem = GetClipboardData(format);
    auto p = mem ? static_cast<const char*>(GlobalLock(mem)) : nullptr;
    if (!p) return 0;
    struct Unlock { HANDLE mem; ~Unlock() { GlobalUnlock(mem); } } unlock{mem};
    size_t size = GlobalSize(mem);
    std::string plain;
    std::string_view data;
    if (!kind) {
        auto w = reinterpret_cast<const wchar_t*>(p);
        plain = utf8({w,wcsnlen(w,size/sizeof(wchar_t))});
        data = plain;
    } else {
        data = {p,strnlen(p,size)};
        if (kind == 1 && !extract_fragment(data)) return 0;
        if (!data.empty() && (data.size() > INT_MAX ||
            !MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,data.data(),int(data.size()),nullptr,0))) return 0;
    }
    *len = data.size();
    if (out && cap < *len) return 0;
    if (out && *len) memcpy(out,data.data(),*len);
    return 1;
} catch (...) { return 0; }

void kova_win_clipboard_copy(const uint8_t* p, size_t len) try {
    auto s = wide(p, len);
    if (s.empty()) return;
    size_t bytes = (s.size()+1)*sizeof(wchar_t);
    auto mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return;
    if (auto dst = GlobalLock(mem)) {
        memcpy(dst, s.c_str(), bytes);
        GlobalUnlock(mem);
        HWND owner = GetActiveWindow();
        HWND temporary = nullptr;
        if (!owner) {
            temporary = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
                                        HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
            owner = temporary;
        }
        if (owner && OpenClipboard(owner)) {
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem)) mem = nullptr;
            CloseClipboard();
        }
        if (temporary) DestroyWindow(temporary);
    }
    if (mem) GlobalFree(mem);
} catch (...) {}

size_t kova_win_clipboard_paste(uint8_t* out, size_t cap) try {
    if (!OpenClipboard(nullptr)) return 0;
    struct Close { ~Close() { CloseClipboard(); } } close;
    auto mem = GetClipboardData(CF_UNICODETEXT);
    if (!mem) return 0;
    auto p = static_cast<const wchar_t*>(GlobalLock(mem));
    if (!p) return 0;
    struct Unlock { HANDLE mem; ~Unlock() { GlobalUnlock(mem); } } unlock{mem};
    auto s = utf8({p, wcsnlen(p, GlobalSize(mem)/sizeof(wchar_t))});
    if (!out) return s.size();
    auto n = prefix(s, cap);
    memcpy(out, s.data(), n);
    return n;
} catch (...) { return 0; }

// Native presentation diagnostics.
unsigned shell_present_count(kova_win_shell_t* s) {
    if (!s->gpu) return 0;
    UINT count = 0;
    if (FAILED(s->gpu->chain->GetLastPresentCount(&count))) return UINT_MAX;
    return count;
}

COLORREF shell_gpu_pixel(kova_win_shell_t* s, UINT x, UINT y) {
    if (!s->gpu) return CLR_INVALID;
    auto& gpu = *s->gpu;
    ComPtr<ID2D1Bitmap1> staging;
    auto props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, gpu.source->GetPixelFormat());
    auto rect = D2D1::RectU(x, y, x+1, y+1);
    D2D1_MAPPED_RECT map{};
    if (FAILED(gpu.context->CreateBitmap(D2D1::SizeU(1, 1), nullptr, 0, props, &staging)) ||
        FAILED(staging->CopyFromBitmap(nullptr, gpu.source.Get(), &rect)) ||
        FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &map))) return CLR_INVALID;
    auto value = RGB(map.bits[2], map.bits[1], map.bits[0]);
    staging->Unmap();
    return value;
}

void shell_force_software(kova_win_shell_t* s) {
    s->gpu.reset();
    s->software = true;
}

size_t shell_ime_cursor_utf8(const wchar_t* s, size_t len, long pos) {
    if (!s || !len) return 0;
    return ime_cursor_utf8({s, len}, pos);
}
