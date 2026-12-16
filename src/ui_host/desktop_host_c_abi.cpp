#include "kova/ui_host/desktop_host_c_abi.h"
#include "kova/pal/kova_render_pal.h"
#include <cstdlib>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <dwmapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
namespace {
using Microsoft::WRL::ComPtr;
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
constexpr uint32_t kMenuCopy = 1001, kMenuPaste = 1002, kMenuSelectAll = 1003, kMenuClear = 1004, kMenuClose = 1009;
constexpr size_t kEventSoftCap = 4096, kEventHardCap = 65536;
static std::wstring utf8_to_wide(const char* s, size_t n = SIZE_MAX) {
    if (!s) return {}; if (n == SIZE_MAX) n = std::strlen(s); if (n == 0) return {};
    int need = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0); if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0'); MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), out.data(), need); return out;
}
static uint32_t encode_utf8(uint32_t cp, uint8_t out[4]) {
    if (cp < 0x80u) { out[0] = static_cast<uint8_t>(cp); return 1; }
    if (cp < 0x800u) { out[0] = static_cast<uint8_t>(0xC0u | (cp >> 6)); out[1] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu)); return 2; }
    if (cp < 0x10000u) { out[0] = static_cast<uint8_t>(0xE0u | (cp >> 12)); out[1] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)); out[2] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu)); return 3; }
    if (cp <= 0x10FFFFu) { out[0] = static_cast<uint8_t>(0xF0u | (cp >> 18)); out[1] = static_cast<uint8_t>(0x80u | ((cp >> 12) & 0x3Fu)); out[2] = static_cast<uint8_t>(0x80u | ((cp >> 6) & 0x3Fu)); out[3] = static_cast<uint8_t>(0x80u | (cp & 0x3Fu)); return 4; }
    return 0;
}
static uint32_t query_key_mods() {
    uint32_t m = 0; if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) m |= 1u; if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) m |= 2u;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) m |= 4u; if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0) m |= 8u; return m;
}
static void enable_dpi_awareness() {
    static std::once_flag once;
    std::call_once(once, [] { HMODULE u32 = GetModuleHandleW(L"user32.dll"); if (!u32) return; using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT); if (auto fn = reinterpret_cast<SetCtxFn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext"))) fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); });
}
static uint32_t query_window_dpi(HWND hwnd) {
    if (HMODULE u32 = GetModuleHandleW(L"user32.dll"); u32 && hwnd) { using GetDpiFn = UINT(WINAPI*)(HWND); if (auto fn = reinterpret_cast<GetDpiFn>(GetProcAddress(u32, "GetDpiForWindow"))) { UINT d = fn(hwnd); if (d >= 48 && d <= 960) return static_cast<uint32_t>(d); } }
    return 96u;
}
static inline uint32_t rgb24_to_rgba8_be(uint32_t rgb, uint8_t alpha = 0xFFu) { return ((rgb & 0x00FFFFFFu) << 8u) | static_cast<uint32_t>(alpha); }
struct VtCellRaw { uint32_t codepoint, fg_rgb, bg_rgb; uint8_t width, attrs; uint16_t reserved; };
struct Win32DesktopHost {
    HWND hwnd = nullptr; bool com_init = false; uint32_t width_px = 1024, height_px = 640, dpi = 96; wchar_t high_surrogate = 0;
    ComPtr<ID2D1Factory> d2d_factory; ComPtr<ID2D1HwndRenderTarget> rt; ComPtr<ID2D1Bitmap> bitmap; uint32_t bmp_w = 0, bmp_h = 0;
    std::vector<uint8_t> rgba_frame, bgra_stage; uint32_t last_frame_w = 0, last_frame_h = 0;
    kova_pal_mono_font_t* cached_font = nullptr; std::string cached_font_family; float cached_font_pt = 0.0f, cached_font_scale = 0.0f;
    std::vector<kova_mono_bg_span_c_t> bg_spans; std::vector<kova_mono_glyph_inst_c_t> glyphs; std::deque<kova_desktop_event_c_t> events;
    ~Win32DesktopHost() { close(); }
    float scale() const noexcept { return static_cast<float>(dpi) / 96.0f; }
    void push_event(const kova_desktop_event_c_t& ev) {
        if (!events.empty()) {
            auto& b = events.back();
            if ((ev.kind == KOVA_DESK_EV_RESIZE || ev.kind == KOVA_DESK_EV_SCALE) && b.kind == ev.kind) { b = ev; return; }
            if (ev.kind == KOVA_DESK_EV_POINTER && ev.pointer_btn == KOVA_DESK_PTR_MOVE && b.kind == KOVA_DESK_EV_POINTER && b.pointer_btn == KOVA_DESK_PTR_MOVE) { b = ev; return; }
            if (ev.kind == KOVA_DESK_EV_WHEEL && b.kind == KOVA_DESK_EV_WHEEL && b.mods == ev.mods) { b.wheel_delta += ev.wheel_delta; return; }
        }
        if (events.size() >= kEventSoftCap) {
            auto it = std::find_if(events.begin(), events.end(), [](const kova_desktop_event_c_t& q) { return q.kind == KOVA_DESK_EV_POINTER && q.pointer_btn == KOVA_DESK_PTR_MOVE; });
            if (it != events.end()) events.erase(it);
        }
        if (events.size() < kEventHardCap) { events.push_back(ev); return; }
        if (ev.kind == KOVA_DESK_EV_CLOSE_REQUESTED) { events.back() = ev; }
    }
    void release_target() { bitmap.Reset(); bmp_w = 0; bmp_h = 0; rt.Reset(); }
    void close() {
        if (cached_font) { kova_pal_mono_font_destroy(cached_font); cached_font = nullptr; }
        release_target(); d2d_factory.Reset();
        if (hwnd) { HWND w = hwnd; hwnd = nullptr; SetWindowLongPtrW(w, GWLP_USERDATA, 0); DestroyWindow(w); }
        if (com_init) { CoUninitialize(); com_init = false; }
    }
    bool ensure_font(const char* family_utf8, float font_size_pt) {
        const char* fam = (family_utf8 && family_utf8[0]) ? family_utf8 : "Cascadia Mono";
        const float pt = std::clamp(font_size_pt, 8.0f, 64.0f), sc = scale();
        if (cached_font && cached_font_family == fam && std::fabs(cached_font_pt - pt) < 0.05f && std::fabs(cached_font_scale - sc) < 0.01f) return true;
        if (cached_font) { kova_pal_mono_font_destroy(cached_font); cached_font = nullptr; }
        static const char* const kFallbacks[] = {"Cascadia Mono", "Consolas", "JetBrains Mono", "Microsoft YaHei UI", "SimSun", "Segoe UI Symbol", "Segoe UI Emoji"};
        cached_font = kova_pal_mono_font_create_fallback(fam, kFallbacks, static_cast<uint32_t>(sizeof(kFallbacks) / sizeof(kFallbacks[0])), pt, sc);
        if (!cached_font) cached_font = kova_pal_mono_font_create("Consolas", pt, sc);
        if (!cached_font) return false;
        cached_font_family = fam; cached_font_pt = pt; cached_font_scale = sc; return true;
    }
    bool ensure_render_target() {
        if (!hwnd || !d2d_factory) return false;
        RECT cl{}; if (!GetClientRect(hwnd, &cl)) return false;
        const UINT32 w = static_cast<UINT32>(std::max<LONG>(1, cl.right - cl.left)), h = static_cast<UINT32>(std::max<LONG>(1, cl.bottom - cl.top));
        width_px = w; height_px = h;
        if (rt) { const D2D1_SIZE_U cur = rt->GetPixelSize(); if (cur.width != w || cur.height != h) { if (FAILED(rt->Resize(D2D1::SizeU(w, h)))) { release_target(); return false; } } return true; }
        D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hp = D2D1::HwndRenderTargetProperties(hwnd, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
        if (FAILED(d2d_factory->CreateHwndRenderTarget(rp, hp, rt.GetAddressOf()))) { rt.Reset(); return false; }
        return true;
    }
    bool paint_current() {
        if (!ensure_render_target()) return false;
        rt->BeginDraw(); rt->Clear(D2D1::ColorF(0x0D1117u, 1.0f));
        if (bitmap && bmp_w > 0 && bmp_h > 0) { rt->DrawBitmap(bitmap.Get(), D2D1::RectF(0.0f, 0.0f, static_cast<float>(width_px), static_cast<float>(height_px)), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR, D2D1::RectF(0.0f, 0.0f, static_cast<float>(bmp_w), static_cast<float>(bmp_h))); }
        const HRESULT hr = rt->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) { release_target(); return false; }
        return SUCCEEDED(hr);
    }
    bool upload_and_paint_bgra(const uint8_t* bgra, uint32_t w, uint32_t h) {
        if (!ensure_render_target() || !bgra || w == 0 || h == 0) return false;
        if (!bitmap || bmp_w != w || bmp_h != h) {
            bitmap.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
            if (FAILED(rt->CreateBitmap(D2D1::SizeU(w, h), bgra, w * 4u, bp, bitmap.GetAddressOf()))) return false;
            bmp_w = w; bmp_h = h;
        } else { D2D1_RECT_U dst = D2D1::RectU(0, 0, w, h); if (FAILED(bitmap->CopyFromMemory(&dst, bgra, w * 4u))) return false; }
        return paint_current();
    }
    void show_context_menu(int32_t sx, int32_t sy) {
        HMENU m = CreatePopupMenu(); if (!m) return;
        AppendMenuW(m, MF_STRING, kMenuCopy, L"\u590d\u5236\tCtrl+Shift+C"); AppendMenuW(m, MF_STRING, kMenuPaste, L"\u7c98\u8d34\tCtrl+Shift+V");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr); AppendMenuW(m, MF_STRING, kMenuSelectAll, L"\u5168\u9009"); AppendMenuW(m, MF_STRING, kMenuClear, L"\u6e05\u5c4f");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr); AppendMenuW(m, MF_STRING, kMenuClose, L"\u5173\u95ed\u7a97\u53e3");
        SetForegroundWindow(hwnd); UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, 0, hwnd, nullptr); DestroyMenu(m);
        if (cmd != 0) { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_MENU_ACTION; ev.action_id = cmd; push_event(ev); }
    }
    LRESULT handle_msg(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: { PAINTSTRUCT ps{}; BeginPaint(win, &ps); (void)paint_current(); EndPaint(win, &ps); return 0; }
            case WM_SETFOCUS: { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_FOCUS; push_event(ev); return 0; }
            case WM_KILLFOCUS: { if (GetCapture() == win) ReleaseCapture(); kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_BLUR; push_event(ev); return 0; }
            case WM_SIZE: {
                if (wp != SIZE_MINIMIZED) {
                    width_px = std::max<uint32_t>(1u, LOWORD(lp)); height_px = std::max<uint32_t>(1u, HIWORD(lp)); release_target();
                    kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_RESIZE; ev.width_px = width_px; ev.height_px = height_px; ev.scale = scale(); push_event(ev); InvalidateRect(win, nullptr, FALSE);
                } return 0;
            }
            case WM_DPICHANGED: {
                const uint32_t nd = LOWORD(wp);
                if (nd >= 48 && nd <= 960) {
                    dpi = nd; if (const RECT* sug = reinterpret_cast<const RECT*>(lp)) SetWindowPos(win, nullptr, sug->left, sug->top, sug->right - sug->left, sug->bottom - sug->top, SWP_NOZORDER | SWP_NOACTIVATE);
                    RECT cl{}; GetClientRect(win, &cl); width_px = static_cast<uint32_t>(std::max<LONG>(1, cl.right - cl.left)); height_px = static_cast<uint32_t>(std::max<LONG>(1, cl.bottom - cl.top)); release_target();
                    kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_SCALE; ev.width_px = width_px; ev.height_px = height_px; ev.scale = scale(); push_event(ev); InvalidateRect(win, nullptr, FALSE);
                } return 0;
            }
            case WM_KEYDOWN: case WM_SYSKEYDOWN: {
                const uint32_t vk = static_cast<uint32_t>(wp), mods = query_key_mods(); const bool is_ctrl = (mods & 2u) != 0, is_alt = (mods & 4u) != 0;
                const bool is_special = vk == VK_RETURN || vk == VK_BACK || vk == VK_TAB || vk == VK_ESCAPE || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT || vk == VK_INSERT || vk == VK_DELETE || (vk >= VK_F1 && vk <= VK_F12) || is_ctrl || is_alt;
                if (is_special && vk != VK_SHIFT && vk != VK_CONTROL && vk != VK_MENU && vk != VK_LSHIFT && vk != VK_RSHIFT && vk != VK_LCONTROL && vk != VK_RCONTROL && vk != VK_LMENU && vk != VK_RMENU) {
                    kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_KEY; ev.key_vk = vk; ev.mods = mods; ev.repeat_flag = ((lp & (1 << 30)) != 0) ? 1u : 0u; push_event(ev);
                    if (is_ctrl || is_alt || vk == VK_RETURN || vk == VK_BACK || vk == VK_TAB || vk == VK_ESCAPE) return 0;
                } return DefWindowProcW(win, msg, wp, lp);
            }
            case WM_CHAR: {
                const uint32_t ch = static_cast<uint32_t>(wp), mods = query_key_mods(); if ((mods & 2u) != 0 || (mods & 4u) != 0 || ch < 0x20u || ch == 0x7Fu) return 0;
                uint32_t cp = ch;
                if (ch >= 0xD800u && ch <= 0xDBFFu) { high_surrogate = static_cast<wchar_t>(ch); return 0; }
                else if (ch >= 0xDC00u && ch <= 0xDFFFu) { if (high_surrogate == 0) return 0; cp = 0x10000u + ((static_cast<uint32_t>(high_surrogate) - 0xD800u) << 10u) + (ch - 0xDC00u); high_surrogate = 0; }
                else { high_surrogate = 0; }
                kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_TEXT; ev.mods = mods; ev.utf8_len = encode_utf8(cp, ev.utf8_bytes); if (ev.utf8_len > 0) push_event(ev); return 0;
            }
            case WM_LBUTTONDOWN: { SetFocus(win); SetCapture(win); kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_POINTER; ev.pointer_x = GET_X_LPARAM(lp); ev.pointer_y = GET_Y_LPARAM(lp); ev.pointer_btn = KOVA_DESK_PTR_LEFT_DOWN; ev.mods = query_key_mods(); push_event(ev); return 0; }
            case WM_MOUSEMOVE: { if ((wp & MK_LBUTTON) != 0) { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_POINTER; ev.pointer_x = GET_X_LPARAM(lp); ev.pointer_y = GET_Y_LPARAM(lp); ev.pointer_btn = KOVA_DESK_PTR_MOVE; ev.mods = query_key_mods(); push_event(ev); } return 0; }
            case WM_LBUTTONUP: { if (GetCapture() == win) ReleaseCapture(); kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_POINTER; ev.pointer_x = GET_X_LPARAM(lp); ev.pointer_y = GET_Y_LPARAM(lp); ev.pointer_btn = KOVA_DESK_PTR_LEFT_UP; ev.mods = query_key_mods(); push_event(ev); return 0; }
            case WM_RBUTTONUP: { POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}; ClientToScreen(win, &pt); show_context_menu(pt.x, pt.y); return 0; }
            case WM_MOUSEWHEEL: { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_WHEEL; ev.wheel_delta = static_cast<int32_t>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA; if (ev.wheel_delta == 0) ev.wheel_delta = (GET_WHEEL_DELTA_WPARAM(wp) > 0) ? 1 : -1; ev.mods = query_key_mods(); push_event(ev); return 0; }
            case WM_CLOSE: case WM_DESTROY: { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_CLOSE_REQUESTED; push_event(ev); return 0; }
            default: return DefWindowProcW(win, msg, wp, lp);
        }
    }
    static LRESULT CALLBACK wnd_proc(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Win32DesktopHost*>(GetWindowLongPtrW(win, GWLP_USERDATA));
        if (msg == WM_NCCREATE) { auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp); self = static_cast<Win32DesktopHost*>(cs->lpCreateParams); SetWindowLongPtrW(win, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); if (self) self->hwnd = win; return DefWindowProcW(win, msg, wp, lp); }
        return self ? self->handle_msg(win, msg, wp, lp) : DefWindowProcW(win, msg, wp, lp);
    }
    bool create(const char* title_utf8, uint32_t req_w, uint32_t req_h) {
        enable_dpi_awareness(); static std::once_flag reg_once; static bool registered = false;
        std::call_once(reg_once, [] { WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.style = CS_HREDRAW | CS_VREDRAW; wc.lpfnWndProc = &Win32DesktopHost::wnd_proc; wc.hInstance = GetModuleHandleW(nullptr); wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_IBEAM)); wc.lpszClassName = L"Kova.DesktopHostWindow"; registered = (RegisterClassExW(&wc) != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS); });
        if (!registered) return false;
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); if (SUCCEEDED(hr)) com_init = true; else if (hr != RPC_E_CHANGED_MODE) return false;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory.GetAddressOf()))) return false;
        const uint32_t w0 = std::max<uint32_t>(160u, req_w), h0 = std::max<uint32_t>(120u, req_h);
        const std::wstring wtitle = utf8_to_wide((title_utf8 && title_utf8[0]) ? title_utf8 : "Kova Terminal");
        const DWORD style = WS_OVERLAPPEDWINDOW; RECT wr{0, 0, static_cast<LONG>(w0), static_cast<LONG>(h0)}; AdjustWindowRectEx(&wr, style, FALSE, 0);
        HWND win = CreateWindowExW(0, L"Kova.DesktopHostWindow", wtitle.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, nullptr, nullptr, GetModuleHandleW(nullptr), this);
        if (!win) return false;
        hwnd = win; dpi = query_window_dpi(hwnd);
        if (dpi > 96) { const float s = scale(); RECT swr{0, 0, std::max<LONG>(320, static_cast<LONG>(std::round(static_cast<float>(w0) * s))), std::max<LONG>(240, static_cast<LONG>(std::round(static_cast<float>(h0) * s)))}; AdjustWindowRectEx(&swr, style, FALSE, 0); SetWindowPos(hwnd, nullptr, 0, 0, swr.right - swr.left, swr.bottom - swr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); }
        const BOOL dark = TRUE; (void)DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        RECT cl{}; GetClientRect(hwnd, &cl); width_px = static_cast<uint32_t>(std::max<LONG>(1, cl.right - cl.left)); height_px = static_cast<uint32_t>(std::max<LONG>(1, cl.bottom - cl.top));
        ShowWindow(hwnd, SW_SHOW); UpdateWindow(hwnd); SetForegroundWindow(hwnd); SetFocus(hwnd); return true;
    }
};
} // namespace
extern "C" {
uintptr_t kova_desktop_host_create(const char* title_utf8, uint32_t width_px, uint32_t height_px) { auto* h = new Win32DesktopHost(); if (!h->create(title_utf8, width_px, height_px)) { delete h; return 0; } return reinterpret_cast<uintptr_t>(h); }
void kova_desktop_host_destroy(uintptr_t handle) { if (handle) delete reinterpret_cast<Win32DesktopHost*>(handle); }
void kova_desktop_host_set_title(uintptr_t handle, const char* title_utf8) { if (!handle || !title_utf8) return; auto* h = reinterpret_cast<Win32DesktopHost*>(handle); if (!h->hwnd) return; const std::wstring wt = utf8_to_wide(title_utf8); if (!wt.empty()) SetWindowTextW(h->hwnd, wt.c_str()); }
bool kova_desktop_host_get_metrics(uintptr_t handle, uint32_t* out_w_px, uint32_t* out_h_px, float* out_scale) {
    if (!handle) return false; auto* h = reinterpret_cast<Win32DesktopHost*>(handle); if (!h->hwnd) return false;
    RECT cl{}; if (GetClientRect(h->hwnd, &cl)) { h->width_px = static_cast<uint32_t>(std::max<LONG>(1, cl.right - cl.left)); h->height_px = static_cast<uint32_t>(std::max<LONG>(1, cl.bottom - cl.top)); }
    if (out_w_px) *out_w_px = h->width_px; if (out_h_px) *out_h_px = h->height_px; if (out_scale) *out_scale = h->scale(); return true;
}
bool kova_desktop_host_pump_and_poll(uintptr_t handle, kova_desktop_event_c_t* out_ev) {
    if (!handle || !out_ev) return false; auto* h = reinterpret_cast<Win32DesktopHost*>(handle);
    if (h->hwnd) { MSG msg{}; uint32_t budget = 128; while (budget-- > 0 && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { if (msg.message == WM_QUIT) { kova_desktop_event_c_t ev{}; ev.kind = KOVA_DESK_EV_CLOSE_REQUESTED; h->push_event(ev); break; } TranslateMessage(&msg); DispatchMessageW(&msg); } }
    if (h->events.empty()) { std::memset(out_ev, 0, sizeof(*out_ev)); return false; }
    *out_ev = h->events.front(); h->events.pop_front(); return true;
}
bool kova_desktop_host_present_rgba8(uintptr_t handle, const uint32_t* pixels, uint32_t width_px, uint32_t height_px, bool is_bgra) {
    if (!handle || !pixels || width_px == 0 || height_px == 0) return false; auto* h = reinterpret_cast<Win32DesktopHost*>(handle);
    const size_t n = static_cast<size_t>(width_px) * static_cast<size_t>(height_px); h->bgra_stage.resize(n * 4u); h->rgba_frame.resize(n * 4u);
    uint8_t *db = h->bgra_stage.data(), *dr = h->rgba_frame.data();
    for (size_t i = 0; i < n; ++i) { const uint32_t w = pixels[i]; uint8_t a = static_cast<uint8_t>(w & 0xFFu), g = static_cast<uint8_t>((w >> 16) & 0xFFu), r = static_cast<uint8_t>((w >> (is_bgra ? 8 : 24)) & 0xFFu), b = static_cast<uint8_t>((w >> (is_bgra ? 24 : 8)) & 0xFFu); db[i*4]=b; db[i*4+1]=g; db[i*4+2]=r; db[i*4+3]=a; dr[i*4]=r; dr[i*4+1]=g; dr[i*4+2]=b; dr[i*4+3]=a; }
    h->last_frame_w = width_px; h->last_frame_h = height_px; return h->upload_and_paint_bgra(db, width_px, height_px);
}
bool kova_desktop_host_measure_mono_font(uintptr_t handle, const char* font_family_utf8, float font_size_pt, float line_height, float* out_cell_w_px, float* out_cell_h_px, float* out_baseline_px) {
    if (!handle) return false; auto* h = reinterpret_cast<Win32DesktopHost*>(handle); if (!h->ensure_font(font_family_utf8, font_size_pt)) return false;
    float cw = 9.0f, ch = 18.0f, base = 14.0f; kova_pal_mono_font_metrics(h->cached_font, &cw, &ch, &base);
    const float eff_ch = std::max(8.0f, std::round(ch * std::clamp(line_height, 0.8f, 3.0f)));
    if (out_cell_w_px) *out_cell_w_px = std::max(4.0f, std::round(cw)); if (out_cell_h_px) *out_cell_h_px = eff_ch; if (out_baseline_px) *out_baseline_px = base + (eff_ch - ch) * 0.5f; return true;
}
bool kova_desktop_host_present_mono_grid(uintptr_t handle, const char* font_family_utf8, float font_size_pt, float line_height, float padding_px, uint32_t cols, uint32_t rows, uint32_t default_bg_rgb, uint32_t default_fg_rgb, uint32_t cursor_col, uint32_t cursor_row, bool cursor_visible, uint32_t cursor_rgb, const uint8_t* vt_cells_ptr, uint32_t vt_cell_stride, bool has_sel, uint32_t sel_start_row, uint32_t sel_start_col, uint32_t sel_end_row, uint32_t sel_end_col, uint32_t sel_rgb) {
    if (!handle || !vt_cells_ptr || cols == 0 || rows == 0 || vt_cell_stride < sizeof(VtCellRaw)) return false;
    auto* host = reinterpret_cast<Win32DesktopHost*>(handle); if (!host->hwnd || !host->ensure_font(font_family_utf8, font_size_pt)) return false;
    float cw = 9.0f, ch = 18.0f, base = 14.0f; if (!kova_desktop_host_measure_mono_font(handle, font_family_utf8, font_size_pt, line_height, &cw, &ch, &base)) return false;
    const uint32_t w = host->width_px, h = host->height_px; if (w == 0 || h == 0) return false;
    const size_t px_n = static_cast<size_t>(w) * static_cast<size_t>(h); host->rgba_frame.resize(px_n * 4u); host->bgra_stage.resize(px_n * 4u);
    host->bg_spans.clear(); host->glyphs.clear(); host->glyphs.reserve(static_cast<size_t>(cols) * static_cast<size_t>(rows) / 2u + 64u);
    const uint32_t def_bg = rgb24_to_rgba8_be(default_bg_rgb, 0xFFu), def_fg = rgb24_to_rgba8_be(default_fg_rgb, 0xFFu), sel_rgba = rgb24_to_rgba8_be(sel_rgb, 0xA8u);
    for (uint32_t r = 0; r < rows; ++r) {
        bool in_bg = false; uint32_t rs = 0, rbg = def_bg;
        for (uint32_t c = 0; c < cols; ++c) {
            VtCellRaw cell{}; std::memcpy(&cell, vt_cells_ptr + (static_cast<size_t>(r) * cols + c) * vt_cell_stride, sizeof(VtCellRaw));
            uint32_t fg = (cell.fg_rgb == 0xFFFFFFFFu || cell.fg_rgb == 0x00E6EDF3u) ? def_fg : rgb24_to_rgba8_be(cell.fg_rgb, 0xFFu);
            uint32_t bg = (cell.bg_rgb == 0xFFFFFFFFu || cell.bg_rgb == 0x000D1117u) ? def_bg : rgb24_to_rgba8_be(cell.bg_rgb, 0xFFu);
            if ((cell.attrs & 0x10u) != 0) std::swap(fg, bg);
            if (bg != def_bg) { if (!in_bg) { in_bg = true; rs = c; rbg = bg; } else if (bg != rbg) { host->bg_spans.push_back({static_cast<uint16_t>(r), static_cast<uint16_t>(rs), static_cast<uint16_t>(c - rs), 0u, rbg, 0.0f}); rs = c; rbg = bg; } }
            else if (in_bg) { host->bg_spans.push_back({static_cast<uint16_t>(r), static_cast<uint16_t>(rs), static_cast<uint16_t>(c - rs), 0u, rbg, 0.0f}); in_bg = false; }
            if ((cell.attrs & 0xA0u) == 0 && cell.width != 0 && cell.codepoint > 0x20u) {
                uint8_t sf = static_cast<uint8_t>(((cell.attrs & 1u) ? 1u : 0u) | ((cell.attrs & 4u) ? 2u : 0u) | ((cell.attrs & 8u) ? 4u : 0u) | ((cell.attrs & 2u) ? 8u : 0u));
                host->glyphs.push_back({cell.codepoint, static_cast<uint16_t>(c), static_cast<uint16_t>(r), fg, cell.width >= 2 ? uint8_t(2) : uint8_t(1), sf, 0u});
            }
        }
        if (in_bg) host->bg_spans.push_back({static_cast<uint16_t>(r), static_cast<uint16_t>(rs), static_cast<uint16_t>(cols - rs), 0u, rbg, 0.0f});
        if (has_sel && r >= sel_start_row && r <= sel_end_row) { const uint32_t sc = (r == sel_start_row) ? std::min(sel_start_col, cols) : 0u, ec = (r == sel_end_row) ? std::min(sel_end_col + 1u, cols) : cols; if (ec > sc) host->bg_spans.push_back({static_cast<uint16_t>(r), static_cast<uint16_t>(sc), static_cast<uint16_t>(ec - sc), 1u, sel_rgba, 0.0f}); }
    }
    if (cursor_visible && cursor_row < rows && cursor_col < cols) host->bg_spans.push_back({static_cast<uint16_t>(cursor_row), static_cast<uint16_t>(cursor_col), 1u, 2u, rgb24_to_rgba8_be(cursor_rgb, 0xCCu), 1.5f});
    kova_mono_grid_batch_c_t batch{cols, rows, std::max(0.0f, padding_px), cw, ch, base, def_bg, true, host->bg_spans.empty() ? nullptr : host->bg_spans.data(), static_cast<uint32_t>(host->bg_spans.size()), host->glyphs.empty() ? nullptr : host->glyphs.data(), static_cast<uint32_t>(host->glyphs.size())};
    if (!kova_pal_draw_mono_grid_rgba(host->rgba_frame.data(), w, h, w * 4u, host->cached_font, &batch)) return false;
    const uint8_t* src = host->rgba_frame.data(); uint8_t* dst = host->bgra_stage.data();
    for (size_t i = 0; i < px_n; ++i) { dst[i*4]=src[i*4+2]; dst[i*4+1]=src[i*4+1]; dst[i*4+2]=src[i*4]; dst[i*4+3]=255u; }
    host->last_frame_w = w; host->last_frame_h = h; return host->upload_and_paint_bgra(dst, w, h);
}
size_t kova_desktop_host_copy_last_frame_rgba8(uintptr_t handle, uint8_t* out_rgba, size_t cap_bytes) {
    if (!handle || !out_rgba || cap_bytes == 0) return 0; auto* h = reinterpret_cast<Win32DesktopHost*>(handle);
    if (h->rgba_frame.empty()) return 0; const size_t n = std::min(cap_bytes, h->rgba_frame.size()); std::memcpy(out_rgba, h->rgba_frame.data(), n); return n;
}
size_t kova_desktop_host_clipboard_read_utf8(uintptr_t handle, uint8_t* out_buf, size_t cap) {
    if (!out_buf || cap == 0) return 0; HWND owner = handle ? reinterpret_cast<Win32DesktopHost*>(handle)->hwnd : nullptr; if (!OpenClipboard(owner)) return 0;
    size_t written = 0; if (HANDLE hd = GetClipboardData(CF_UNICODETEXT)) { if (const auto* ws = static_cast<const wchar_t*>(GlobalLock(hd))) { int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr); if (need > 1) { std::string u8(static_cast<size_t>(need), '\0'); WideCharToMultiByte(CP_UTF8, 0, ws, -1, u8.data(), need, nullptr, nullptr); written = std::min(cap, static_cast<size_t>(need - 1)); std::memcpy(out_buf, u8.data(), written); } GlobalUnlock(hd); } }
    CloseClipboard(); return written;
}
bool kova_desktop_host_clipboard_write_utf8(uintptr_t handle, const uint8_t* utf8, size_t len) {
    if (!utf8 || len == 0) return false; HWND owner = handle ? reinterpret_cast<Win32DesktopHost*>(handle)->hwnd : nullptr;
    std::wstring w = utf8_to_wide(reinterpret_cast<const char*>(utf8), len); if (w.empty() || !OpenClipboard(owner)) return false;
    EmptyClipboard(); const size_t bytes = (w.size() + 1u) * sizeof(wchar_t); HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes); bool ok = false;
    if (mem) { if (void* dst = GlobalLock(mem)) { std::memcpy(dst, w.c_str(), bytes); GlobalUnlock(mem); ok = (SetClipboardData(CF_UNICODETEXT, mem) != nullptr); } if (!ok) GlobalFree(mem); }
    CloseClipboard(); return ok;
}
} // extern "C"
#else
extern "C" {
uintptr_t kova_desktop_host_create(const char*, uint32_t, uint32_t) { return 0; } void kova_desktop_host_destroy(uintptr_t) {} void kova_desktop_host_set_title(uintptr_t, const char*) {} bool kova_desktop_host_get_metrics(uintptr_t, uint32_t*, uint32_t*, float*) { return false; } bool kova_desktop_host_pump_and_poll(uintptr_t, kova_desktop_event_c_t*) { return false; } bool kova_desktop_host_present_rgba8(uintptr_t, const uint32_t*, uint32_t, uint32_t, bool) { return false; } bool kova_desktop_host_measure_mono_font(uintptr_t, const char*, float, float, float*, float*, float*) { return false; } bool kova_desktop_host_present_mono_grid(uintptr_t, const char*, float, float, float, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, bool, uint32_t, const uint8_t*, uint32_t, bool, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return false; } size_t kova_desktop_host_copy_last_frame_rgba8(uintptr_t, uint8_t*, size_t) { return 0; } size_t kova_desktop_host_clipboard_read_utf8(uintptr_t, uint8_t*, size_t) { return 0; } bool kova_desktop_host_clipboard_write_utf8(uintptr_t, const uint8_t*, size_t) { return false; }
} // extern "C"
#endif
extern "C" {
uintptr_t kova_desktop_host_alloc(size_t bytes) { return bytes == 0 ? 0 : reinterpret_cast<uintptr_t>(std::calloc(1, bytes)); }
void kova_desktop_host_free(uintptr_t ptr) { if (ptr != 0) std::free(reinterpret_cast<void*>(ptr)); }
} // extern "C"
