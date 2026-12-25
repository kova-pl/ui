#include "kova/ffi/kova_ui_os_caps.h"
#include "kova/ui_host/win32_host.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <bit>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <mutex>
#include <ranges>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <dxgi1_2.h>
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include "win32_accessibility.hpp"
#ifndef __ITfContextOwner_INTERFACE_DEFINED__
struct ITfContextOwner : IUnknown { virtual HRESULT STDMETHODCALLTYPE GetACPFromPoint(const POINT*, DWORD, LONG*) = 0; virtual HRESULT STDMETHODCALLTYPE GetTextExt(LONG, LONG, RECT*, BOOL*) = 0; virtual HRESULT STDMETHODCALLTYPE GetScreenExt(RECT*) = 0;
virtual HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS*) = 0; virtual HRESULT STDMETHODCALLTYPE GetWnd(HWND*) = 0; virtual HRESULT STDMETHODCALLTYPE GetAttribute(REFGUID, VARIANT*) = 0; };
#endif
#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#endif
namespace kova::ui_host { namespace { struct Win32ThreadState { uint32_t interactive_count = 0; bool quit_posted = false; bool quit_pending = false; }; thread_local Win32ThreadState g_win32_thread_state; struct Win32HostHooks { virtual ~Win32HostHooks() = default; virtual void on_wake_msg(uint64_t) noexcept = 0; virtual void on_dpi_msg_test(uint32_t, uint32_t, uint32_t, bool) = 0; }; struct HostHookEntry { Win32HostHooks* hooks = nullptr; bool fail_wake = false; uint32_t last_ev_dpi = 0; }; std::mutex g_wake_fail_mu; std::unordered_map<const Win32NativeHost*, HostHookEntry> g_host_hooks; void bind_host_hooks(const Win32NativeHost* h, Win32HostHooks* hk) noexcept { try { std::lock_guard lk(g_wake_fail_mu); if (hk) g_host_hooks[h].hooks = hk; else g_host_hooks.erase(h); } catch (...) {} } Win32HostHooks* get_host_hooks(const Win32NativeHost* h) noexcept { std::lock_guard lk(g_wake_fail_mu); const auto it = g_host_hooks.find(h); return it == g_host_hooks.end() ? nullptr : it->second.hooks; } bool consume_wake_post_fail(const Win32NativeHost* h) noexcept { std::lock_guard lk(g_wake_fail_mu); const auto it = g_host_hooks.find(h); if (it == g_host_hooks.end() || !it->second.fail_wake) return false; it->second.fail_wake = false; return true; } constexpr uint32_t kWin32WakeMsg = 0x804Bu; constexpr int kWin32PumpQuit = -2; using kova::ui::kNoNode; using kova::view_backend::BOUNDARY_REPAINT_LAYER; void require(bool cond, const char* msg) { if (!cond) throw std::invalid_argument(msg); } WinBackdrop checked_backdrop(uint32_t v) {
require(v <= static_cast<uint32_t>(WinBackdrop::MicaAlt), "unknown WinBackdrop value"); return static_cast<WinBackdrop>(v); } struct Utf8Scalar { uint32_t value; size_t bytes; }; Utf8Scalar decode_scalar(std::string_view in) noexcept {
const auto lead = static_cast<uint8_t>(in.front()); if (lead < 0x80) return {lead, 1}; if (lead < 0xc2 || lead > 0xf4) return {0xfffd, 1};
const size_t len = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4; uint32_t sc = lead & (0x7fu >> len); size_t used = 1; for (size_t i = 1; i < len; ++i) { if (i >= in.size()) return {0xfffd, used};
const auto b = static_cast<uint8_t>(in[i]); if ((b & 0xc0) != 0x80) return {0xfffd, used}; sc = (sc << 6) | (b & 0x3f); ++used; } constexpr uint32_t kMin[] = {0, 0x80, 0x800, 0x10000};
if (sc < kMin[len - 1] || sc > 0x10ffff || (sc >= 0xd800 && sc <= 0xdfff)) return {0xfffd, len}; return {sc, len}; }
#ifdef _WIN32
void discard_host_quit() noexcept {
if (!g_win32_thread_state.quit_pending) return;
MSG m{};
while (PeekMessageW(&m, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE)) {}
g_win32_thread_state.quit_pending = false;
}
#endif
#ifdef _WIN32
using Microsoft::WRL::ComPtr; template <class T> void release_com(T*& p) noexcept { if (p) p->Release(); p = nullptr; } UINT window_dpi(HWND win) noexcept { using Fn = UINT(WINAPI*)(HWND); const HMODULE u32 = GetModuleHandleW(L"user32.dll");
const auto fn = u32 ? reinterpret_cast<Fn>(GetProcAddress(u32, "GetDpiForWindow")) : nullptr; UINT d = fn ? fn(win) : 0; if (!d) { if (const HDC dc = GetDC(win)) { d = UINT(GetDeviceCaps(dc, LOGPIXELSX)); ReleaseDC(win, dc); } }
return d == 0 ? kWin32BaseDpi : std::clamp(d, 48u, 960u); } void enable_per_monitor_dpi() noexcept { using Fn = BOOL(WINAPI*)(HANDLE); const HMODULE u32 = GetModuleHandleW(L"user32.dll");
if (const auto fn = u32 ? reinterpret_cast<Fn>(GetProcAddress(u32, "SetProcessDpiAwarenessContext")) : nullptr)
(void)fn(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4))); } class ScopedIme { public: HIMC value = nullptr; explicit ScopedIme(HWND w) noexcept : w_(w), value(w ? ImmGetContext(w) : nullptr) {}
~ScopedIme() { if (value) ImmReleaseContext(w_, value); } private: HWND w_; }; std::optional<std::u16string> comp_str(HIMC ctx, DWORD idx) { const LONG bytes = ImmGetCompositionStringW(ctx, idx, nullptr, 0);
if (bytes < 0) return std::nullopt; std::u16string out(size_t(bytes) / 2, u'\0'); if (bytes > 0) ImmGetCompositionStringW(ctx, idx, out.data(), DWORD(bytes)); return out; }
class Win32TextContext final : public ITfContextOwner { public: HWND window; float scale; std::shared_ptr<const ui::TextInputClient> client;
Win32TextContext(HWND w, float s, std::shared_ptr<const ui::TextInputClient> c) : window(w), scale(s), client(std::move(c)) {}
void detach() noexcept { window = nullptr; } std::optional<RECT> physical_rect(Rect r) const noexcept { if (!window) return std::nullopt; POINT tl{LONG(std::floor(r.x * scale)), LONG(std::floor(r.y * scale))};
POINT br{LONG(std::ceil((r.x + std::max(1.0f, r.w)) * scale)), LONG(std::ceil((r.y + std::max(1.0f, r.h)) * scale))};
return RECT{tl.x, tl.y, br.x, br.y}; } HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override { if (!out) return E_POINTER;
if (iid == IID_IUnknown || iid == __uuidof(ITfContextOwner)) { *out = static_cast<ITfContextOwner*>(this); AddRef(); return S_OK; } *out = nullptr; return E_NOINTERFACE; } ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
ULONG STDMETHODCALLTYPE Release() noexcept override { const ULONG r = --refs_; if (!r) delete this; return r; } HRESULT STDMETHODCALLTYPE GetACPFromPoint(const POINT* pt, DWORD, LONG* acp) noexcept override { if (!pt || !acp) return E_INVALIDARG;
if (!window || !client) return TF_E_DISCONNECTED; POINT cl = *pt; if (!ScreenToClient(window, &cl)) return E_FAIL; try { const auto idx = client->character_index_at({cl.x / scale, cl.y / scale}); *acp = idx ? LONG(*idx) : 0; return S_OK;
} catch (...) { return E_FAIL; } } HRESULT STDMETHODCALLTYPE GetTextExt(LONG s, LONG e, RECT* out, BOOL* clipped) noexcept override {
if (!out || !clipped || s < 0 || e < s) return E_INVALIDARG; if (!window || !client) return TF_E_DISCONNECTED; *clipped = FALSE; try {
const auto b = client->bounds_for_range({uint32_t(s), uint32_t(e)}); if (!b) return E_FAIL; auto pr = physical_rect(*b); if (!pr) return TF_E_DISCONNECTED;
ClientToScreen(window, reinterpret_cast<POINT*>(&pr->left)); ClientToScreen(window, reinterpret_cast<POINT*>(&pr->right)); *out = *pr; return S_OK; } catch (...) { return E_FAIL; } }
HRESULT STDMETHODCALLTYPE GetScreenExt(RECT* out) noexcept override { if (!out) return E_INVALIDARG; if (!window) return TF_E_DISCONNECTED;
RECT cl{}; if (!GetClientRect(window, &cl)) return E_FAIL; ClientToScreen(window, reinterpret_cast<POINT*>(&cl.left)); ClientToScreen(window, reinterpret_cast<POINT*>(&cl.right)); *out = cl; return S_OK; }
HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS* st) noexcept override { if (!st) return E_INVALIDARG; *st = {}; return S_OK; } HRESULT STDMETHODCALLTYPE GetWnd(HWND* out) noexcept override { if (!out) return E_INVALIDARG; *out = window; return S_OK; }
HRESULT STDMETHODCALLTYPE GetAttribute(REFGUID, VARIANT* out) noexcept override { if (!out) return E_INVALIDARG; VariantInit(out); return S_OK; } private:
std::atomic<ULONG> refs_{1}; }; struct WinGpuSurface final : ui::GpuSurface { ComPtr<IDXGISwapChain1> chain; explicit WinGpuSurface(IDXGISwapChain1* c) : chain(c) {} };
#endif
} Win32Surface win32_surface(PrimitiveKind p) noexcept { const auto v = static_cast<uint8_t>(p); return v <= static_cast<uint8_t>(Win32Surface::Overlay) ? static_cast<Win32Surface>(v) : Win32Surface::View; }
std::string_view win32_surface_name(Win32Surface s) noexcept { static constexpr std::array<std::string_view, 8> kNames{"View", "Text", "Image", "Scroll", "VirtualList", "Input", "Canvas", "Overlay"};
const auto i = static_cast<size_t>(s); return i < kNames.size() ? kNames[i] : "Unknown"; } std::string_view win32_role_name(Role r) noexcept { return ui::role_name(r); } Win32UiaRole win32_uia_role(Role r) noexcept {
static constexpr std::array<Win32UiaRole, 26> kRoles{{ {50033, "Pane", 0}, {50026, "Group", 0}, {50020, "Text", 1}, {50020, "Text", 0},
{50000, "Button", 0}, {50005, "Hyperlink", 0}, {50006, "Image", 0}, {50008, "List", 0}, {50007, "ListItem", 0}, {50007, "ListItem", 0}, {50004, "Edit", 0}, {50032, "Window", 0},
{50017, "StatusBar", 0}, {50009, "Menu", 0}, {50011, "MenuItem", 0}, {50018, "Tab", 0}, {50019, "TabItem", 0}, {50033, "Pane", 0}, {50023, "Tree", 0}, {50024, "TreeItem", 0},
{50036, "Table", 0}, {50029, "DataItem", 0}, {50029, "DataItem", 0}, {50035, "HeaderItem", 0}, {50038, "Separator", 0}, {50020, "Text", 0} }}; const auto i = static_cast<size_t>(r);
return i < kRoles.size() ? kRoles[i] : Win32UiaRole{50033, "Pane", 0}; } std::u16string utf8_to_utf16(std::string_view utf8) { std::u16string out; out.reserve(utf8.size()); while (!utf8.empty()) { const auto sc = decode_scalar(utf8);
utf8.remove_prefix(std::min(sc.bytes, utf8.size())); if (sc.value <= 0xffff) out.push_back(char16_t(sc.value)); else { const uint32_t o = sc.value - 0x10000; out.push_back(char16_t(0xd800 + (o >> 10))); out.push_back(char16_t(0xdc00 + (o & 0x3ff))); } }
return out; } std::vector<Win32TextSpanSegment> resolve_win32_text_spans( std::string_view utf8, std::span<const ui::TextSpanRun> spans, uint32_t default_color) { if (utf8.empty()) return {};
std::vector<uint32_t> b2u(utf8.size() + 1, UINT32_MAX); uint32_t u16 = 0; for (size_t i = 0; i < utf8.size();) { b2u[i] = u16; const auto lead = uint8_t(utf8[i]); size_t step = 1; uint32_t units = 1; if (lead >= 0x80) {
if ((lead & 0xe0) == 0xc0 && i + 2 <= utf8.size()) step = 2; else if ((lead & 0xf0) == 0xe0 && i + 3 <= utf8.size()) step = 3; else if ((lead & 0xf8) == 0xf0 && i + 4 <= utf8.size()) { step = 4; units = 2; } } i += step; u16 += units;
} b2u[utf8.size()] = u16; if (spans.empty()) return {{0, u16, default_color, 0, 0}}; std::vector<Win32TextSpanSegment> out; uint32_t cur = 0; size_t last_b = 0; for (const auto& sp : spans) {
if (sp.byte_begin < last_b || sp.byte_begin >= sp.byte_end || sp.byte_end > utf8.size()) continue;
const uint32_t b16 = b2u[sp.byte_begin], e16 = b2u[sp.byte_end]; if (b16 == UINT32_MAX || e16 == UINT32_MAX || e16 <= b16) continue; if (b16 > cur) out.push_back({cur, b16, default_color, 0, 0});
out.push_back({b16, e16, sp.color ? sp.color : default_color, sp.bg, sp.flags}); cur = e16; last_b = sp.byte_end; }
if (cur < u16) out.push_back({cur, u16, default_color, 0, 0}); return out; } bool step_win32_spring(Win32Spring& s, float seconds) noexcept {
return kova_scene_step_spring_1d(&s.value, &s.velocity, s.target, s.stiffness, s.damping, seconds, 1e-4f); } namespace {
using Affine = std::array<float, 6>; Affine concat_affine(const Affine& l, const Affine& p) noexcept { const auto [a, b, c, d, x, y] = l; const auto [u, v, w, z, tx, ty] = p;
return {a * u + b * w, a * v + b * z, c * u + d * w, c * v + d * z, x * u + y * w + tx, x * v + y * z + ty}; } Rect aabb_of(const Affine& m, float w, float h) noexcept { const auto [a, b, c, d, x, y] = m;
const float l = std::min({0.0f, a * w, c * h, a * w + c * h}), t = std::min({0.0f, b * w, d * h, b * w + d * h}); return {x + l, y + t, std::max({0.0f, a * w, c * h, a * w + c * h}) - l, std::max({0.0f, b * w, d * h, b * w + d * h}) - t}; }
Rect isect_rect(Rect a, Rect b) noexcept { const float l = std::max(a.x, b.x), t = std::max(a.y, b.y); return {l, t, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - l), std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - t)}; }
bool is_scroll_surf(Win32Surface s) noexcept { return s == Win32Surface::Scroll || s == Win32Surface::VirtualList; } template <typename Nodes>
std::vector<Win32Layer> plan_layers_impl(Nodes&& nodes, std::span<const Win32SurfaceBinding> surfaces, float scale) {
struct Geo { Affine tf{1, 0, 0, 1, 0, 0}; std::optional<Rect> clip; NodeId group = kNoNode; bool overlay = false; }; std::vector<Win32Layer> layers(1);
if (surfaces.empty()) { for (const auto& n : nodes) layers.back().paint_nodes.push_back(n.id); return layers; }
const size_t cnt = std::ranges::size(nodes); std::vector<std::pair<NodeId, uint32_t>> slots; slots.reserve(cnt); uint32_t nxt = 0; for (const auto& n : nodes) slots.emplace_back(n.id, nxt++);
std::sort(slots.begin(), slots.end(), [](const auto& a, const auto& b) { return a.first < b.first; }); const auto find_slot = [&](NodeId id) -> std::optional<uint32_t> {
const auto it = std::lower_bound(slots.begin(), slots.end(), id, [](const auto& e, NodeId t) { return e.first < t; }); return (it != slots.end() && it->first == id) ? std::optional(it->second) : std::nullopt; };
std::vector<std::pair<NodeId, Win32LayerKind>> ext; ext.reserve(surfaces.size()); std::vector<uint8_t> ext_sub(cnt, 0);
for (const auto& s : surfaces) { if (s.kind == Win32LayerKind::GpuView || s.kind == Win32LayerKind::WebView2) { ext.emplace_back(s.node_id, s.kind); if (const auto sl = find_slot(s.node_id)) ext_sub[*sl] = 1;
} } std::stable_sort(ext.begin(), ext.end(), [](const auto& a, const auto& b) { return a.first < b.first; }); if (!ext.empty()) { size_t o = 0;
for (size_t i = 0; i < ext.size(); ++i) if (i + 1 >= ext.size() || ext[i + 1].first != ext[i].first) ext[o++] = ext[i]; ext.resize(o); } uint32_t rslot = uint32_t(cnt); for (const auto& n : nodes | std::views::reverse) { --rslot;
if (n.parent && ext_sub[rslot]) { if (const auto ps = find_slot(n.parent)) ext_sub[*ps] = 1; } } std::vector<Geo> child_geo(cnt);
std::vector<Win32Layer> overlays; uint32_t cslot = 0; for (const auto& n : nodes) { const uint32_t si = cslot++; Geo g{}; if (n.parent) {
const auto ps = find_slot(n.parent); if (!ps) throw std::out_of_range("unknown Win32 layer parent"); g = child_geo[*ps]; } const auto& b = n.bounds; const auto& c = n.composite;
g.tf = concat_affine({c.a, c.b, c.c, c.d, (b.x + c.tx) * scale, (b.y + c.ty) * scale}, g.tf); const float op = (b.w > 0 && b.h > 0) ? std::clamp(c.opacity, 0.0f, 1.0f) : 0.0f; g.overlay |= (n.surface == Win32Surface::Overlay);
auto& ord = g.overlay ? overlays : layers; if (op < 1 && ext_sub[si]) { auto& grp = ord.emplace_back(); grp.kind = Win32LayerKind::OpacityGroup; grp.node_id = n.id; grp.parent_group = g.group; grp.opacity = op; g.group = n.id; }
if (ord.empty() || ord.back().kind != Win32LayerKind::Direct2D || ord.back().parent_group != g.group) ord.emplace_back().parent_group = g.group;
(g.overlay ? ord.back().overlay_nodes : ord.back().paint_nodes).push_back(n.id); const float w = b.w * scale, h = b.h * scale;
const auto sf = std::lower_bound(ext.begin(), ext.end(), n.id, [](const auto& e, NodeId t) { return e.first < t; }); if (sf != ext.end() && sf->first == n.id) { auto& ly = ord.emplace_back();
ly.kind = sf->second; ly.node_id = n.id; ly.parent_group = g.group; ly.transform = g.tf; ly.scroll_clip = g.clip; ly.local_clip = {0, 0, w, h}; ly.radius = std::clamp(n.paint.radius * scale, 0.0f, std::max(0.0f, std::min(w, h) / 2));
ly.viewport = ui::GpuViewport::from_logical(b.w, b.h, scale); } if (is_scroll_surf(n.surface)) { const Rect cl = aabb_of(g.tf, w, h);
g.clip = g.clip ? isect_rect(*g.clip, cl) : cl; g.tf = concat_affine({1, 0, 0, 1, -c.scroll_x * scale, -c.scroll_y * scale}, g.tf); } child_geo[si] = g; } auto fo = overlays.begin();
if (fo != overlays.end() && fo->kind == Win32LayerKind::Direct2D && layers.back().kind == Win32LayerKind::Direct2D && fo->parent_group == layers.back().parent_group) {
layers.back().overlay_nodes = std::move(fo->overlay_nodes); ++fo; } layers.insert(layers.end(), std::make_move_iterator(fo), std::make_move_iterator(overlays.end())); return layers; } }
std::vector<Win32Layer> plan_win32_layers(std::span<const Win32ContractNode> n, std::span<const Win32SurfaceBinding> s, float scale) { return plan_layers_impl(n, s, scale); }
#ifdef _WIN32
std::shared_ptr<const ui::GpuSurface> win32_gpu_surface(IDXGISwapChain1* c) { return c ? std::make_shared<WinGpuSurface>(c) : nullptr; }
#endif
struct Win32NativeHost::Impl : Win32HostHooks { Win32HostOptions options; uint32_t dpi; WinBackdrop backdrop, configured_backdrop; KovaScene* scene = nullptr; std::unordered_map<NodeId, Win32ContractNode> nodes; std::unordered_map<NodeId, Win32TextEditState> edit_states;
std::unordered_map<NodeId, ui::PreparedTextHandle> deferred_prepared; std::vector<NodeId> roots; std::unordered_map<NodeId, uint32_t> visual_ids;
std::vector<Win32CompositionVisual> visuals; std::vector<Win32Transition> transitions; Win32FrameStats frame; uint64_t frames = 0, operations = 0;
uint32_t next_visual_id = 1; std::unordered_map<NodeId, std::shared_ptr<const ui::TextInputClient>> text_inputs;
mutable std::mutex ev_mu; std::deque<Win32DesktopEvent> ev_q; std::atomic<uint64_t> win_gen{0}, coalesced_rsz{0}, stale_drops{0}; std::atomic<bool> session_open{false}, wake_inflight{false}; bool minimized = false, captured = false, interactive_counted = false; struct ExternalSurface {
std::shared_ptr<ui::GpuViewHost> gpu; Win32WebView2Binding webview; ~ExternalSurface() { if (gpu) gpu->shutdown(); } }; using SurfaceMap = std::unordered_map<NodeId, std::shared_ptr<ExternalSurface>>; SurfaceMap surfaces;
#ifdef _WIN32
struct NativeEditor { HWND window; std::shared_ptr<ITfContext> context; }; std::unordered_map<NodeId, NativeEditor> editors; NodeId text_focus = kNoNode; ComPtr<Win32TextContext> text_context; char16_t pending_surrogate = 0; DWORD candidate_mask = 1;
bool ime_session = false, native_window_created = false, com_initialized = false, backdrop_applied = false; bool painting = false, uia_reading = false;
mutable std::mutex hwnd_mu; HWND hwnd = nullptr; std::shared_ptr<detail::UiaWindow> uia_window; uint64_t uia_revision = 0, accessibility_revision = 1; NodeId uia_focus = kNoNode;
ID2D1Factory* d2d_factory = nullptr; IDWriteFactory* dwrite_factory = nullptr; ID2D1HwndRenderTarget* render_target = nullptr;
ID2D1SolidColorBrush* render_brush = nullptr; bool render_target_pooled_layers = false; std::unordered_map<uint64_t, ComPtr<IDWriteTextFormat>> text_format_cache;
std::optional<SurfaceMap> pending_surfaces; ui::HatchRegistry hatches; std::unordered_map<NodeId, ui::Hatch<ui::Win32View>> hatch_keys; void revoke_hatch(NodeId id) noexcept {
if (auto it = hatch_keys.find(id); it != hatch_keys.end()) { hatches.revoke(it->second); hatch_keys.erase(it); } } void clear_hatches() noexcept { hatches.clear(); hatch_keys.clear(); }
#endif
explicit Impl(Win32HostOptions val) : options(std::move(val)), dpi(options.dpi), backdrop(options.backdrop), configured_backdrop(options.backdrop) {
require(dpi >= 48 && dpi <= 960, "invalid Win32 DPI"); scene = kova_scene_create(KOVA_SCENE_FLAG_NONE); } ~Impl() {
#ifdef _WIN32
close_native_window(false);
#endif
clear_surfaces(); kova_scene_destroy(scene); } SurfaceMap& edit_surfaces() {
#ifdef _WIN32
if (painting) { if (!pending_surfaces) pending_surfaces.emplace(surfaces); return *pending_surfaces; }
#endif
return surfaces; } void replace_surface(NodeId id, std::shared_ptr<ExternalSurface> s) { auto& b = edit_surfaces(); if (s) { const auto old = std::exchange(b[id], std::move(s)); } else { const auto old = b.extract(id); } }
void clear_surfaces() { SurfaceMap old; old.swap(edit_surfaces()); } Win32ContractNode& require_node(NodeId id) { const auto it = nodes.find(id);
if (it == nodes.end()) throw std::out_of_range("unknown Win32 host node"); return it->second; } const Win32ContractNode& require_node(NodeId id) const { const auto it = nodes.find(id);
if (it == nodes.end()) throw std::out_of_range("unknown Win32 host node"); return it->second; } float scale() const noexcept { return float(dpi) / float(kWin32BaseDpi); }
float physical_edge(float l) const noexcept { return std::round(l * scale()); } Rect physical_rect(Rect l) const noexcept { const float x0 = physical_edge(l.x), y0 = physical_edge(l.y), x1 = physical_edge(l.x + l.w), y1 = physical_edge(l.y + l.h);
return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)}; } Win32TextEditState text_edit_state(NodeId id) const { const auto it = edit_states.find(id); auto st = it == edit_states.end() ? Win32TextEditState{} : it->second;
#ifdef _WIN32
if (const auto ed = editors.find(id); ed != editors.end()) { const HWND ew = ed->second.window; st.focused = GetFocus() == ew; if (st.focused) { const ScopedIme im(ew);
if (im.value && ImmGetCompositionStringW(im.value, GCS_COMPSTR, nullptr, 0) > 0) st.composing = true;
} DWORD s = 0, e = 0; SendMessageW(ew, EM_GETSEL, reinterpret_cast<WPARAM>(&s), reinterpret_cast<LPARAM>(&e)); st.selection_start = s; st.selection_end = e; }
#endif
return st; } bool human_editing(NodeId id) const { const auto s = text_edit_state(id); return s.focused || s.composing; }
void sync_node_from_scene(NodeId id, Win32ContractNode& n, ui::PreparedTextHandle prep = {}, bool update_prep = false) { KovaSceneNodeSnapshotC snap{};
if (!kova_scene_get_node(scene, id, &snap)) return; n.id = id; n.parent = snap.parent; n.structural_slot_id = snap.structural_slot_id;
n.boundary_flags = snap.boundary_flags; n.repaint_layer = snap.repaint_layer != 0; n.primitive = static_cast<PrimitiveKind>(snap.primitive); n.role = static_cast<Role>(snap.role);
n.surface = win32_surface(n.primitive); n.uia = win32_uia_role(n.role); n.accessibility.heading_level = snap.heading_level ? std::optional<uint8_t>(snap.heading_level) : std::nullopt;
if (snap.heading_level) n.uia.heading_level = snap.heading_level; n.bounds = snap.bounds; n.border_width = snap.border_width; n.paint_order = snap.paint_order;
n.composite = snap.presented_composite; n.paint = snap.paint; n.font_token = snap.font_token; n.font_size = snap.font_size; n.text_origin_x = snap.text_origin_x; n.text_origin_y = snap.text_origin_y;
n.font_variant_numeric = snap.tabular_nums ? ui::FontVariantNumeric::TabularNums : ui::FontVariantNumeric::Normal; if (update_prep) {
n.prepared_text = std::move(prep); n.legacy_text = !n.prepared_text || n.prepared_text->format != ui::PreparedTextFormat::DirectWrite; n.legacy_text_width = -1; } uint32_t len = 0;
if (const char* p = kova_scene_node_name(scene, id, &len)) { n.name.assign(p, len); n.name_utf16 = utf8_to_utf16(n.name); } if (const char* p = kova_scene_node_role_desc(scene, id, &len)) n.accessibility.role_description.assign(p, len);
if (const char* p = kova_scene_node_text(scene, id, &len)) { n.text.assign(p, len); n.text_utf16 = utf8_to_utf16(n.text); } uint32_t sc = 0;
const auto* sp = kova_scene_node_text_spans(scene, id, &sc); n.text_spans.assign(sp ? sp : nullptr, sp ? sp + sc : nullptr);
n.children.resize(snap.child_count); if (snap.child_count) (void)kova_scene_children(scene, id, n.children.data(), snap.child_count); }
void refresh_roots_and_children() { const uint32_t rc = kova_scene_roots(scene, nullptr, 0); roots.resize(rc); if (rc) (void)kova_scene_roots(scene, roots.data(), rc);
const auto visit = [&](const auto& self, NodeId id) -> void { auto it = nodes.find(id); if (it == nodes.end()) return; const uint32_t cc = kova_scene_children(scene, id, nullptr, 0); it->second.children.resize(cc);
if (cc) (void)kova_scene_children(scene, id, it->second.children.data(), cc); for (NodeId ch : it->second.children) self(self, ch); }; for (NodeId r : roots) visit(visit, r); } void recompute_geometry() {
const auto visit = [&](const auto& self, NodeId id, float px, float py) -> void { auto& n = require_node(id);
n.world_bounds = {px + n.bounds.x, py + n.bounds.y, n.bounds.w, n.bounds.h}; n.physical_bounds = physical_rect(n.world_bounds); for (NodeId ch : n.children) self(self, ch, n.world_bounds.x, n.world_bounds.y);
}; for (NodeId r : roots) visit(visit, r, 0, 0); } static std::span<const NodeId> ordered_children(const Win32ContractNode& n) noexcept {
return n.paint_children.empty() ? std::span(n.children) : std::span(n.paint_children); } void rebuild_visuals(bool count_changes) {
for (auto it = visual_ids.begin(); it != visual_ids.end();) { const auto n = nodes.find(it->first); if (n == nodes.end() || !n->second.repaint_layer) { if (count_changes) ++frame.visuals_removed;
it = visual_ids.erase(it); } else ++it; } for (auto& [_, n] : nodes) n.visual_id = 0; std::vector<Win32CompositionVisual> next; const auto ensure_vis = [&](NodeId id) { if (auto it = visual_ids.find(id); it != visual_ids.end()) return it->second;
const uint32_t v = next_visual_id++; visual_ids.emplace(id, v); if (count_changes) ++frame.visuals_added; return v; }; const auto visit = [&](const auto& self, NodeId id, uint32_t pvis, float pvx, float pvy) -> void { auto& n = require_node(id);
uint32_t cur_vis = pvis; float nx = pvx, ny = pvy; if (n.repaint_layer) { const uint32_t v = ensure_vis(id); n.visual_id = v; const Rect ph = n.physical_bounds;
next.push_back({v, id, pvis, {ph.x - physical_edge(pvx), ph.y - physical_edge(pvy), ph.w, ph.h}, ph, n.composite.opacity});
cur_vis = v; nx = n.world_bounds.x; ny = n.world_bounds.y; } const auto po = [&](NodeId ch) { return require_node(ch).paint_order; }; if (std::ranges::any_of(n.children, po)) { n.paint_children = n.children;
std::ranges::stable_sort(n.paint_children, {}, po); } else n.paint_children.clear(); for (NodeId ch : ordered_children(n)) self(self, ch, cur_vis, nx, ny);
}; for (NodeId r : roots) visit(visit, r, 0, 0, 0); visuals = std::move(next); } WinBackdrop requested_backdrop() const {
const auto find = [&](const auto& self, NodeId id) -> const Win32ContractNode* { const auto it = nodes.find(id); if (it == nodes.end()) return nullptr; if (it->second.paint.backdrop != 0) return &it->second;
for (NodeId ch : it->second.children) if (const auto* m = self(self, ch)) return m; return nullptr; }; for (NodeId r : roots) if (const auto* m = find(find, r)) return static_cast<WinBackdrop>(m->paint.backdrop);
return configured_backdrop; } std::vector<const Win32ContractNode*> preorder() const { std::vector<const Win32ContractNode*> out; out.reserve(nodes.size()); const auto visit = [&](const auto& self, NodeId id) -> void {
const auto& n = require_node(id); out.push_back(&n); for (NodeId ch : n.children) self(self, ch); }; for (NodeId r : roots) visit(visit, r);
return out; } std::vector<Win32Layer> composition_layers() const { auto ord = preorder(); std::vector<Win32SurfaceBinding> b; b.reserve(surfaces.size());
for (const auto& [id, s] : surfaces) b.push_back({id, s->gpu ? Win32LayerKind::GpuView : Win32LayerKind::WebView2});
return plan_layers_impl(ord | std::views::transform([](const auto* n) -> const auto& { return *n; }), b, scale()); } void sync_native_frame() {
#ifdef _WIN32
if (!hwnd) return; apply_backdrop(); InvalidateRect(hwnd, nullptr, FALSE); refresh_text_geometry();
#endif
} void apply_owned(const kova::ui::MountBatch& batch) { for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i);
if (op.opcode == KOVA_MOUNT_CREATE_NODE && op.payload.create.placement.parent == kNoNode) require(op.payload.create.placement.before == kNoNode, "root nodes cannot have a sibling anchor");
if (op.opcode == KOVA_MOUNT_SET_PAINT) (void)checked_backdrop(op.payload.paint.backdrop); if (op.opcode == KOVA_MOUNT_SET_TEXT && nodes.contains(op.node_id)) { const auto ed = human_editing(op.node_id);
(void)kova_scene_set_node_editing(scene, op.node_id, ed, false); } } const auto raw = batch.bytes(); KovaSceneApplyStatsC sc{};
require(kova_scene_apply_mount_batch(scene, reinterpret_cast<const uint8_t*>(raw.data()), raw.size(), &sc) == KOVA_SCENE_OK, "invalid Win32 MountBatch"); frame = {}; frame.operations = sc.op_count;
frame.dirty_tier_ops = {sc.dirty_composite, sc.dirty_paint, sc.dirty_layout, sc.dirty_tree}; if (sc.retired_count > 0) { std::vector<uint32_t> ret(sc.retired_count); const uint32_t n = kova_scene_retired_nodes(scene, ret.data(), sc.retired_count);
for (uint32_t i = 0; i < n; ++i) { const NodeId rid = ret[i]; edit_states.erase(rid); deferred_prepared.erase(rid);
#ifdef _WIN32
if (text_focus == rid) (void)clear_text_focus(false); revoke_hatch(rid); editors.erase(rid);
#endif
text_inputs.erase(rid); replace_surface(rid, nullptr); nodes.erase(rid); } std::erase_if(transitions, [&](const Win32Transition& t) { return !nodes.contains(t.node_id); }); }
#ifdef _WIN32
std::vector<NodeId> native_txt;
#endif
for (uint32_t i = 0; i < batch.size(); ++i) { const auto op = batch.op(i); if (op.opcode == KOVA_MOUNT_REMOVE_NODE || !kova_scene_contains(scene, op.node_id)) continue; auto& nd = nodes[op.node_id]; if (op.opcode == KOVA_MOUNT_SET_COMPOSITE)
std::erase_if(transitions, [&](const Win32Transition& t) { return t.node_id == op.node_id; }); if (op.opcode == KOVA_MOUNT_SET_TEXT) { auto prep = batch.prepared_text(op.payload.text); if (kova_scene_is_node_editing(scene, op.node_id)) {
deferred_prepared.insert_or_assign(op.node_id, std::move(prep)); } else { deferred_prepared.erase(op.node_id); sync_node_from_scene(op.node_id, nd, std::move(prep), true); ++frame.text_updates;
#ifdef _WIN32
if (editors.contains(op.node_id)) native_txt.push_back(op.node_id);
#endif
} continue; } sync_node_from_scene(op.node_id, nd); } refresh_roots_and_children(); recompute_geometry(); rebuild_visuals(true);
const auto next_bd = requested_backdrop(); frame.backdrop_changed = next_bd != backdrop; backdrop = next_bd; ++frames; operations += frame.operations; sync_native_frame();
#ifdef _WIN32
for (NodeId id : native_txt) { if (auto it = editors.find(id); it != editors.end() && !human_editing(id)) SetWindowTextW(it->second.window, reinterpret_cast<LPCWSTR>(require_node(id).text_utf16.c_str())); }
#endif
} void reconcile_pending_text(NodeId id) { const bool ed = human_editing(id); (void)kova_scene_set_node_editing(scene, id, ed, false); if (ed) return;
if (kova_scene_flush_deferred_text(scene) > 0 && nodes.contains(id)) { ui::PreparedTextHandle prep; if (auto it = deferred_prepared.find(id); it != deferred_prepared.end()) { prep = std::move(it->second);
deferred_prepared.erase(it); } sync_node_from_scene(id, nodes.at(id), std::move(prep), true);
#ifdef _WIN32
if (auto ed_it = editors.find(id); ed_it != editors.end()) SetWindowTextW(ed_it->second.window, reinterpret_cast<LPCWSTR>(nodes.at(id).text_utf16.c_str())); if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
#endif
} } float property_value(const Win32ContractNode& n, PropertyId p) const { switch (p) { case PropertyId::Opacity: return n.composite.opacity;
case PropertyId::ScrollX: return n.composite.scroll_x; case PropertyId::ScrollY: return n.composite.scroll_y; default: throw std::invalid_argument("property is not compositor-animated");
} } bool push_ev(Win32DesktopEvent e) { if (!session_open.load()) { ++stale_drops; return false; } const uint64_t g = win_gen.load(); if (e.generation && e.generation != g) { ++stale_drops; return false; }
e.generation = g; std::lock_guard lk(ev_mu); if (!session_open.load() || win_gen.load() != g) { ++stale_drops; return false; } if (e.kind == Win32EventKind::Resize && !ev_q.empty() && ev_q.back().kind == Win32EventKind::Resize) { ev_q.back() = e; ++coalesced_rsz; return true; }
if (ev_q.size() >= 256) { if (e.kind != Win32EventKind::CloseRequested) return false; auto it = std::find_if(ev_q.begin(), ev_q.end(), [](const Win32DesktopEvent& q) { return q.kind != Win32EventKind::CloseRequested && q.kind != Win32EventKind::Wake && q.kind != Win32EventKind::FrameOpportunity; }); if (it == ev_q.end()) it = std::find_if(ev_q.begin(), ev_q.end(), [](const Win32DesktopEvent& q) { return q.kind != Win32EventKind::CloseRequested; }); if (it == ev_q.end()) it = ev_q.begin(); const bool erased_frame = it->kind == Win32EventKind::FrameOpportunity; ev_q.erase(it); if (erased_frame && std::none_of(ev_q.begin(), ev_q.end(), [](const Win32DesktopEvent& q) { return q.kind == Win32EventKind::FrameOpportunity; })) wake_inflight.store(false); } ev_q.push_back(e); return true; }
void begin_session() { if (session_open.load()) return; if (options.window_mode == Win32WindowMode::Interactive) { if (g_win32_thread_state.interactive_count++ == 0) {
#ifdef _WIN32
discard_host_quit();
#endif
g_win32_thread_state.quit_posted = false; g_win32_thread_state.quit_pending = false; } interactive_counted = true; }
minimized = captured = false; win_gen.fetch_add(1); { std::lock_guard lk(ev_mu); ev_q.clear(); wake_inflight.store(false); } session_open.store(true); }
void end_session_locked() noexcept { const bool was = session_open.exchange(false); if (was) win_gen.fetch_add(1); captured = false;
{ std::lock_guard lk(ev_mu); ev_q.clear(); wake_inflight.store(false); } if (std::exchange(interactive_counted, false)) { if (--g_win32_thread_state.interactive_count == 0) { g_win32_thread_state.quit_posted = true; g_win32_thread_state.quit_pending = true;
#ifdef _WIN32
PostQuitMessage(0);
#endif
} } }
void on_client_resize_px(uint32_t pw, uint32_t ph, bool min_flag) { if (!session_open.load()) return; if (min_flag) { if (!minimized) { minimized = true; push_ev({Win32EventKind::Minimize, win_gen.load()}); } return; }
const bool was_min = std::exchange(minimized, false); if (was_min) push_ev({Win32EventKind::Restore, win_gen.load()}); if (!pw || !ph) return;
const float sc = scale(); const uint32_t lw = std::max(1u, uint32_t(std::lround(pw / sc))), lh = std::max(1u, uint32_t(std::lround(ph / sc)));
options.width = lw; options.height = lh; recompute_geometry(); rebuild_visuals(false);
push_ev({Win32EventKind::Resize, win_gen.load(), 0, 0, sc, int32_t(lw), int32_t(lh), pw, ph, dpi, 0}); }
void on_dpi_change(uint32_t nd, uint32_t pw, uint32_t ph) { require(nd >= 48 && nd <= 960, "invalid Win32 DPI"); dpi = nd; sync_render_target_dpi(); on_client_resize_px(pw, ph, minimized); } void on_wake_message(uint64_t msg_gen) noexcept { std::lock_guard lk(ev_mu); const uint64_t g = win_gen.load(); const bool gen_ok = (sizeof(uintptr_t) < sizeof(uint64_t)) ? (uint64_t(uintptr_t(g)) == msg_gen) : (msg_gen == g); if (!session_open.load() || !gen_ok) { ++stale_drops; return; } if (!wake_inflight.load()) return; if (std::none_of(ev_q.begin(), ev_q.end(), [](const Win32DesktopEvent& q) { return q.kind == Win32EventKind::FrameOpportunity; })) { if (ev_q.size() < 256) ev_q.push_back({Win32EventKind::FrameOpportunity, g}); else wake_inflight.store(false); } } void on_wake_msg(uint64_t g) noexcept override { on_wake_message(g); } template <class Fn> bool handle_dpi_changed_msg(uint32_t nd, Fn&& reposition) { if (nd < 48 || nd > 960) return false; dpi = nd; const auto [pw, ph] = std::forward<Fn>(reposition)(); on_dpi_change(nd, pw, ph); return true; } void on_dpi_msg_test(uint32_t nd, uint32_t pw, uint32_t ph, bool sep) override { (void)handle_dpi_changed_msg(nd, [&]() -> std::pair<uint32_t, uint32_t> { on_client_resize_px(pw, ph, false); if (sep) push_ev({Win32EventKind::Focus, win_gen.load()}); return {pw, ph}; }); } void sync_render_target_dpi() noexcept {
#ifdef _WIN32
if (render_target) render_target->SetDpi(float(dpi), float(dpi));
#endif
}
void set_property_value(Win32ContractNode& n, PropertyId p, float v) { uint32_t kind = 0; switch (p) { case PropertyId::Opacity: n.composite.opacity = v; kind = KOVA_SCENE_PROP_OPACITY; break;
case PropertyId::ScrollX: n.composite.scroll_x = v; kind = KOVA_SCENE_PROP_SCROLL_X; break; case PropertyId::ScrollY: n.composite.scroll_y = v; kind = KOVA_SCENE_PROP_SCROLL_Y; break;
default: throw std::invalid_argument("property is not compositor-animated"); } (void)kova_scene_set_node_composite_prop(scene, n.id, kind, v); }
#ifdef _WIN32
bool text_input_composing(NodeId id) const { const auto c = text_context ? text_context->client : nullptr; return text_focus == id && GetFocus() == hwnd && c && c->composing(); } std::shared_ptr<const ui::TextInputClient> clear_text_focus(bool cancel) {
auto old = std::move(text_context); text_focus = kNoNode; pending_surrogate = 0; candidate_mask = 1; const bool comp = std::exchange(ime_session, false); if (!old) return {}; const auto c = old->client; const HWND tw = old->window; old->detach();
if (comp && tw && GetFocus() == tw) { const ScopedIme im(tw); if (im.value) ImmNotifyIME(im.value, NI_COMPOSITIONSTR, CPS_CANCEL, 0); } if (cancel) (void)c->cancel_composition();
return c; } void refresh_text_geometry() const noexcept { if (!text_context || !hwnd || GetFocus() != hwnd) return; text_context->scale = scale();
try { const auto cb = text_context->client->caret_bounds(); if (!cb) return; const auto pr = text_context->physical_rect(*cb); if (!pr) return;
const ScopedIme im(hwnd); if (!im.value) return; for (DWORD i = 0; i < 4; ++i) { if (!(candidate_mask & (1u << i))) continue; CANDIDATEFORM cf{}; cf.dwIndex = i; cf.dwStyle = CFS_CANDIDATEPOS; cf.ptCurrentPos = {pr->left, pr->bottom};
ImmSetCandidateWindow(im.value, &cf); } } catch (...) {} } void apply_backdrop() noexcept { if (!hwnd) return; const BOOL dark = options.dark_mode ? TRUE : FALSE; (void)DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
const int mat = dwm_system_backdrop_type(backdrop); const HRESULT hr = DwmSetWindowAttribute(hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &mat, sizeof(mat));
MARGINS m = (backdrop == WinBackdrop::Mica || backdrop == WinBackdrop::Acrylic || backdrop == WinBackdrop::MicaAlt)
? MARGINS{-1, -1, -1, -1} : MARGINS{}; (void)DwmExtendFrameIntoClientArea(hwnd, &m); backdrop_applied = SUCCEEDED(hr); } static D2D1_COLOR_F d2d_color(uint32_t bits) noexcept { const auto c = host_rgba8(bits);
return {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f}; } void release_render_target() noexcept { release_com(render_brush);
release_com(render_target); render_target_pooled_layers = false; } void release_graphics() noexcept { release_render_target(); text_format_cache.clear(); release_com(d2d_factory); release_com(dwrite_factory); backdrop_applied = false; }
IDWriteTextFormat* cached_text_format(uint32_t font_token, float font_size) noexcept { if (!dwrite_factory) return nullptr; const uint64_t fam_bit = font_token == 4 ? 1ull : 0ull; const uint64_t wt_bit = (font_token == 2 || font_token == 3) ? 1ull : 0ull;
const uint64_t key = (static_cast<uint64_t>(std::bit_cast<uint32_t>(font_size)) << 2) | (fam_bit << 1) | wt_bit;
if (const auto it = text_format_cache.find(key); it != text_format_cache.end()) return it->second.Get(); ComPtr<IDWriteTextFormat> fmt; const wchar_t* fam = fam_bit ? L"Consolas" : L"Segoe UI";
const DWRITE_FONT_WEIGHT wt = wt_bit ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL; if (FAILED(dwrite_factory->CreateTextFormat(fam, nullptr, wt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, font_size, L"",
fmt.GetAddressOf()))) { return nullptr; } try { if (text_format_cache.size() >= 128) text_format_cache.clear(); return text_format_cache.emplace(key, std::move(fmt)).first->second.Get(); } catch (...) { return nullptr; } }
bool ensure_render_target() noexcept { if (!hwnd || !d2d_factory) return false; RECT cl{}; if (!GetClientRect(hwnd, &cl)) return false;
const D2D1_SIZE_U sz{UINT32(std::max<LONG>(1, cl.right - cl.left)), UINT32(std::max<LONG>(1, cl.bottom - cl.top))}; if (render_target) {
const auto cur = render_target->GetPixelSize(); if ((cur.width != sz.width || cur.height != sz.height) && FAILED(render_target->Resize(sz))) {
release_render_target(); return false; } render_target->SetDpi(float(dpi), float(dpi)); return true; } D2D1_RENDER_TARGET_PROPERTIES rp{}; rp.dpiX = rp.dpiY = float(dpi); D2D1_HWND_RENDER_TARGET_PROPERTIES wp{}; wp.hwnd = hwnd; wp.pixelSize = sz;
if (FAILED(d2d_factory->CreateHwndRenderTarget(rp, wp, &render_target))) { render_target = nullptr; return false; } if (FAILED(render_target->CreateSolidColorBrush(D2D1_COLOR_F{1, 1, 1, 1}, &render_brush))) { release_render_target(); return false; }
ComPtr<ID2D1DeviceContext> d2d1_1; render_target_pooled_layers = SUCCEEDED(render_target->QueryInterface(IID_PPV_ARGS(d2d1_1.GetAddressOf())));
(void)render_target->SetDpi(float(dpi), float(dpi)); return true; } void draw_node(ID2D1RenderTarget& rt, ID2D1SolidColorBrush& br, const Win32ContractNode& n,
const D2D1::Matrix3x2F& ptf, bool pooled_layers) noexcept { const float op = std::clamp(n.composite.opacity, 0.0f, 1.0f); if (n.bounds.w <= 0 || n.bounds.h <= 0 || op == 0) return;
const auto tf = D2D1::Matrix3x2F(n.composite.a, n.composite.b, n.composite.c, n.composite.d, n.bounds.x + n.composite.tx, n.bounds.y + n.composite.ty) * ptf; rt.SetTransform(tf); bool pushed_layer = false; ID2D1Layer* layer = nullptr;
if (op < 1.0f) { if (!pooled_layers && FAILED(rt.CreateLayer(nullptr, &layer))) return; auto params = D2D1::LayerParameters(); params.opacity = op; rt.PushLayer(params, layer); pushed_layer = true; }
const D2D1_RECT_F rect{0, 0, n.bounds.w, n.bounds.h}; const float rad = std::clamp(n.paint.radius, 0.0f, std::min(n.bounds.w, n.bounds.h) / 2);
if (host_rgba8(n.paint.bg).a) { br.SetColor(d2d_color(n.paint.bg)); if (rad > 0) rt.FillRoundedRectangle({rect, rad, rad}, &br); else rt.FillRectangle(rect, &br);
} if (n.border_width > 0 && host_rgba8(n.paint.border_color).a) { br.SetColor(d2d_color(n.paint.border_color)); if (rad > 0) rt.DrawRoundedRectangle({rect, rad, rad}, &br, n.border_width); else rt.DrawRectangle(rect, &br, n.border_width); }
if (!n.text_utf16.empty() && dwrite_factory && (n.surface == Win32Surface::Text || (n.surface == Win32Surface::Input && !editors.contains(n.id)))) {
if (IDWriteTextFormat* fmt = cached_text_format(n.font_token, n.font_size)) { br.SetColor(d2d_color(n.paint.color ? n.paint.color : 0xf5f5f5ff));
rt.DrawText(reinterpret_cast<const wchar_t*>(n.text_utf16.data()), UINT32(n.text_utf16.size()), fmt, rect, &br); } } auto ctf = tf; const bool sc = is_scroll_surf(n.surface);
if (sc) { rt.PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED); ctf = D2D1::Matrix3x2F::Translation(-n.composite.scroll_x, -n.composite.scroll_y) * tf; }
for (NodeId ch : ordered_children(n)) if (auto it = nodes.find(ch); it != nodes.end()) draw_node(rt, br, it->second, ctf, pooled_layers);
if (sc) rt.PopAxisAlignedClip(); if (pushed_layer) { rt.SetTransform(tf); rt.PopLayer(); if (layer != nullptr) layer->Release(); } }
HRESULT draw_frame(ID2D1RenderTarget& rt, ID2D1SolidColorBrush* cached_brush, bool pooled_layers) { ComPtr<ID2D1SolidColorBrush> owned_brush;
ID2D1SolidColorBrush* active_brush = cached_brush; if (!active_brush) { const HRESULT hr = rt.CreateSolidColorBrush(D2D1_COLOR_F{1, 1, 1, 1}, owned_brush.GetAddressOf()); if (FAILED(hr)) return hr;
active_brush = owned_brush.Get(); } rt.BeginDraw(); const bool trans = backdrop != WinBackdrop::None && backdrop != WinBackdrop::Automatic; rt.Clear(trans ? D2D1_COLOR_F{0, 0, 0, 0} : D2D1_COLOR_F{0.08f, 0.08f, 0.09f, 1});
for (NodeId r : roots) draw_node(rt, *active_brush, require_node(r), D2D1::Matrix3x2F::Identity(), pooled_layers); return rt.EndDraw(); } void paint_frame() { if (ensure_render_target() &&
draw_frame(*render_target, render_brush, render_target_pooled_layers) == HRESULT(D2DERR_RECREATE_TARGET)) { release_render_target(); } }
void paint_client(HDC dc) { RECT bounds{}; if (!dc || !d2d_factory || !hwnd || !GetClientRect(hwnd, &bounds)) return; const auto props = D2D1::RenderTargetProperties( D2D1_RENDER_TARGET_TYPE_DEFAULT,
D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), float(dpi), float(dpi)); ComPtr<ID2D1DCRenderTarget> target; if (FAILED(d2d_factory->CreateDCRenderTarget(&props, target.GetAddressOf()))) return; ComPtr<ID2D1DeviceContext> d2d1_1;
const bool pooled = SUCCEEDED(target->QueryInterface(IID_PPV_ARGS(d2d1_1.GetAddressOf()))); if (SUCCEEDED(target->BindDC(dc, &bounds))) (void)draw_frame(*target.Get(), nullptr, pooled);
} bool publish_uia_tree(HWND win) { if (uia_reading || !uia_window || uia_window->hwnd() != win) return false; struct Guard { bool& f; ~Guard() { f = false; } } g{uia_reading}; uia_reading = true; auto tree = std::make_shared<detail::UiaTree>();
RECT cl{}; GetClientRect(win, &cl); tree->nodes.push_back({.bounds = {0, 0, float(cl.right), float(cl.bottom)}});
const auto visit = [&](auto&& self, NodeId id, size_t parent) -> void { const auto& n = require_node(id); const size_t idx = tree->nodes.size(); tree->nodes[parent].children.push_back(idx);
tree->nodes.push_back({id, {}, n.role, n.accessibility, n.name.empty() ? n.text : n.name, n.text, n.physical_bounds, parent, {}});
const uint32_t vc = kova_scene_virtual_ax_children(scene, id, nullptr, 0); if (vc > 0) { std::vector<uint32_t> vids(vc); (void)kova_scene_virtual_ax_children(scene, id, vids.data(), vc); const float sc = scale();
for (uint32_t vid : vids) { KovaVirtualAxItemC vi{}; if (!kova_scene_get_virtual_ax_item(scene, id, vid, &vi)) continue; const size_t vidx = tree->nodes.size(); tree->nodes[idx].children.push_back(vidx);
ui::AccessibilityMetadata md{vi.heading_level ? std::optional<uint8_t>(vi.heading_level) : std::nullopt, {}};
Rect pb{n.physical_bounds.x + vi.local_bounds.x * sc, n.physical_bounds.y + vi.local_bounds.y * sc, vi.local_bounds.w * sc, vi.local_bounds.h * sc};
tree->nodes.push_back({id, {vi.stable_key_utf8, vi.stable_key_len}, static_cast<Role>(vi.role), std::move(md), {vi.label_utf8, vi.label_len}, {vi.value_utf8, vi.value_len}, pb, idx, {}, vi.flags}); } }
for (NodeId ch : n.children) self(self, ch, idx);
}; for (NodeId r : roots) visit(visit, r, 0); uia_window->publish(std::move(tree)); return true; } static LRESULT CALLBACK window_proc(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(win, GWLP_USERDATA)); if (msg == WM_NCCREATE) { self = static_cast<Impl*>(reinterpret_cast<const CREATESTRUCTW*>(lp)->lpCreateParams);
SetWindowLongPtrW(win, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self)); if (self) { std::lock_guard lk(self->hwnd_mu); self->hwnd = win; self->native_window_created = true; }
return DefWindowProcW(win, msg, wp, lp); } return self ? self->handle_msg(win, msg, wp, lp) : DefWindowProcW(win, msg, wp, lp); } LRESULT handle_msg(HWND win, UINT msg, WPARAM wp, LPARAM lp) {
if (msg == detail::UiaWindow::query_message) return (wp == reinterpret_cast<WPARAM>(uia_window.get()) && uia_window) ? publish_uia_tree(win) : 0;
if (msg == WM_GETOBJECT && detail::is_uia_root_request(lp)) { if (!uia_window) uia_window = std::make_shared<detail::UiaWindow>(win);
if (publish_uia_tree(win)) return detail::uia_window_provider(uia_window, wp, lp); } switch (msg) { case WM_MOUSEACTIVATE: if (const int r = win32_window_policy(options.window_mode).mouse_activate_result) return r;
break; case WM_PAINT: { if (painting) return 0; painting = true; PAINTSTRUCT ps{}; BeginPaint(win, &ps); paint_frame(); EndPaint(win, &ps);
while (pending_surfaces) { SurfaceMap nxt = std::move(*pending_surfaces); pending_surfaces.reset(); surfaces.swap(nxt); } painting = false;
return 0; } case kWin32WakeMsg: on_wake_message(uint64_t(wp)); return 0;
case WM_SETFOCUS: push_ev({Win32EventKind::Focus, win_gen.load()}); return 0; case WM_KILLFOCUS: if (GetCapture() == win) ReleaseCapture(); captured = false; (void)clear_text_focus(true); push_ev({Win32EventKind::Blur, win_gen.load()}); return 0;
case WM_KEYDOWN: case WM_SYSKEYDOWN: push_ev({Win32EventKind::KeyDown, win_gen.load(), 0, 0, scale(), 0, 0, 0, 0, dpi, uint32_t(wp)}); break;
case WM_KEYUP: case WM_SYSKEYUP: push_ev({Win32EventKind::KeyUp, win_gen.load(), 0, 0, scale(), 0, 0, 0, 0, dpi, uint32_t(wp)}); break;
case WM_LBUTTONDOWN: SetCapture(win); captured = true; push_ev({Win32EventKind::Pointer, win_gen.load(), GET_X_LPARAM(lp) / scale(), GET_Y_LPARAM(lp) / scale(), scale()}); return 0;
case WM_MOUSEMOVE: push_ev({Win32EventKind::Pointer, win_gen.load(), GET_X_LPARAM(lp) / scale(), GET_Y_LPARAM(lp) / scale(), scale()}); return 0;
case WM_LBUTTONUP: if (GetCapture() == win) ReleaseCapture(); captured = false; push_ev({Win32EventKind::Pointer, win_gen.load(), GET_X_LPARAM(lp) / scale(), GET_Y_LPARAM(lp) / scale(), scale()}); return 0;
case WM_PRINTCLIENT: paint_client(reinterpret_cast<HDC>(wp)); return 0; case WM_SIZE: on_client_resize_px(LOWORD(lp), HIWORD(lp), wp == SIZE_MINIMIZED); release_render_target(); InvalidateRect(win, nullptr, FALSE); refresh_text_geometry(); return 0;
case WM_DPICHANGED: { const auto* sug = reinterpret_cast<const RECT*>(lp); if (handle_dpi_changed_msg(LOWORD(wp), [&]() -> std::pair<uint32_t, uint32_t> { release_render_target();
if (sug) SetWindowPos(win, nullptr, sug->left, sug->top, sug->right - sug->left, sug->bottom - sug->top, SWP_NOZORDER | SWP_NOACTIVATE);
RECT cl{}; GetClientRect(win, &cl); return {uint32_t(std::max<LONG>(1, cl.right - cl.left)), uint32_t(std::max<LONG>(1, cl.bottom - cl.top))}; })) {
apply_backdrop(); InvalidateRect(win, nullptr, FALSE); refresh_text_geometry(); } return 0; } case WM_ERASEBKGND: return 1; case WM_CLOSE: if (GetCapture() == win) ReleaseCapture(); captured = false; push_ev({Win32EventKind::CloseRequested, win_gen.load()}); return 0;
case WM_DESTROY: end_session_locked(); return 0; case WM_NCDESTROY: { if (auto p = std::exchange(uia_window, nullptr)) p->disconnect(); { std::lock_guard lk(hwnd_mu); if (hwnd == win) { hwnd = nullptr; native_window_created = false; } }
const LRESULT r = DefWindowProcW(win, msg, wp, lp); SetWindowLongPtrW(win, GWLP_USERDATA, 0);
(void)clear_text_focus(false); clear_hatches(); clear_surfaces(); editors.clear(); release_graphics(); return r; } } return DefWindowProcW(win, msg, wp, lp); }
bool create_native_window() { if (hwnd) return true; enable_per_monitor_dpi(); static std::once_flag once; static bool reg = false;
std::call_once(once, [] { WNDCLASSEXW wc{}; wc.cbSize = sizeof(wc); wc.style = CS_HREDRAW | CS_VREDRAW; wc.lpfnWndProc = &Impl::window_proc;
wc.hInstance = GetModuleHandleW(nullptr); wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"Kova.Win32NativeHost";
reg = RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS; }); if (!reg) return false; if (!com_initialized) { const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
if (SUCCEEDED(hr)) com_initialized = true; else if (hr != RPC_E_CHANGED_MODE) return false; } const auto title = utf8_to_utf16(options.title);
const DWORD st = options.window_mode == Win32WindowMode::Accessory ? (WS_POPUP | WS_BORDER) : (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN); const DWORD ex = win32_window_policy(options.window_mode).extended_style;
RECT wr{0, 0, LONG(std::max(1u, options.width)), LONG(std::max(1u, options.height))}; (void)AdjustWindowRectEx(&wr, st, FALSE, ex); const HWND w = CreateWindowExW(ex, L"Kova.Win32NativeHost", reinterpret_cast<LPCWSTR>(title.c_str()), st,
CW_USEDEFAULT, CW_USEDEFAULT, wr.right - wr.left, wr.bottom - wr.top, nullptr, nullptr, GetModuleHandleW(nullptr), this); if (!w) return false; { std::lock_guard lk(hwnd_mu); hwnd = w; native_window_created = true; } dpi = window_dpi(w); if (dpi != kWin32BaseDpi) {
RECT scaled{0, 0, LONG(std::lround(std::max(1u, options.width) * scale())), LONG(std::lround(std::max(1u, options.height) * scale()))};
using AdjustForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT); const HMODULE u32 = GetModuleHandleW(L"user32.dll"); const auto adj = u32 ? reinterpret_cast<AdjustForDpiFn>(GetProcAddress(u32, "AdjustWindowRectExForDpi")) : nullptr;
if (adj) (void)adj(&scaled, st, FALSE, ex, dpi); else (void)AdjustWindowRectEx(&scaled, st, FALSE, ex); (void)SetWindowPos(hwnd, nullptr, 0, 0, scaled.right - scaled.left, scaled.bottom - scaled.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE); }
if (!d2d_factory) (void)D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory); if (!dwrite_factory) (void)DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dwrite_factory));
begin_session(); recompute_geometry(); rebuild_visuals(false); apply_backdrop(); return true; } void close_native_window(bool = true) noexcept { end_session_locked(); HWND w = nullptr; { std::lock_guard lk(hwnd_mu); w = std::exchange(hwnd, nullptr); native_window_created = false; }
if (w && GetCapture() == w) ReleaseCapture(); (void)clear_text_focus(false); if (auto p = std::exchange(uia_window, nullptr)) p->disconnect();
clear_hatches(); clear_surfaces(); editors.clear(); if (w) { SetWindowLongPtrW(w, GWLP_USERDATA, 0); DestroyWindow(w); } release_graphics(); if (com_initialized) { CoUninitialize(); com_initialized = false; } }
#endif
}; Win32NativeHost::Win32NativeHost(Win32HostOptions opt) : impl_(std::make_unique<Impl>(std::move(opt))) {
#if defined(_WIN32)
    kova_os_caps_init_win32();
#endif
bind_host_hooks(this, impl_.get()); } Win32NativeHost::~Win32NativeHost() { bind_host_hooks(this, nullptr); }
Win32NativeHost::Win32NativeHost(Win32NativeHost&& o) noexcept : impl_(std::move(o.impl_)) { bind_host_hooks(&o, nullptr); bind_host_hooks(this, impl_.get()); } Win32NativeHost& Win32NativeHost::operator=(Win32NativeHost&& o) noexcept { if (this != &o) { bind_host_hooks(&o, nullptr); impl_ = std::move(o.impl_); bind_host_hooks(this, impl_.get()); } return *this; }
void Win32NativeHost::apply(const kova::ui::MountBatch& batch) { if (!batch.bytes().empty()) impl_->apply_owned(batch); }
void Win32NativeHost::apply(std::span<const std::byte> bytes) { if (!bytes.empty()) apply(kova::ui::MountBatch{bytes}); } void Win32NativeHost::reset() { impl_->edit_states.clear(); impl_->deferred_prepared.clear(); impl_->clear_surfaces();
#ifdef _WIN32
(void)impl_->clear_text_focus(false); for (const auto& [id, _] : impl_->editors) impl_->revoke_hatch(id); impl_->editors.clear();
#endif
kova_scene_clear(impl_->scene); impl_->text_inputs.clear(); impl_->nodes.clear(); impl_->roots.clear(); impl_->visual_ids.clear(); impl_->visuals.clear(); impl_->transitions.clear();
impl_->frame = {}; impl_->frames = 0; impl_->operations = 0; impl_->next_visual_id = 1; impl_->backdrop = impl_->configured_backdrop;
impl_->sync_native_frame(); } void Win32NativeHost::set_dpi(uint32_t d) { require(d >= 48 && d <= 960, "invalid Win32 DPI");
if (impl_->dpi == d) return; impl_->dpi = d; impl_->sync_render_target_dpi(); impl_->recompute_geometry(); impl_->rebuild_visuals(false); impl_->sync_native_frame(); }
uint32_t Win32NativeHost::dpi() const noexcept { return impl_->dpi; } float Win32NativeHost::dpi_scale() const noexcept { return impl_->scale(); } float Win32NativeHost::logical_to_physical(float l) const noexcept { return impl_->physical_edge(l); }
float Win32NativeHost::physical_to_logical(float p) const noexcept { return p / impl_->scale(); } void Win32NativeHost::set_backdrop(WinBackdrop b) {
(void)checked_backdrop(static_cast<uint32_t>(b)); impl_->configured_backdrop = impl_->backdrop = b; impl_->sync_native_frame(); }
WinBackdrop Win32NativeHost::backdrop() const noexcept { return impl_->backdrop; } int32_t Win32NativeHost::dwm_systembackdrop_type() const noexcept { return dwm_system_backdrop_type(impl_->backdrop); }
NodeId Win32NativeHost::root() const noexcept { return kova_scene_root(impl_->scene); } std::vector<NodeId> Win32NativeHost::root_ids() const { return impl_->roots; } const Win32ContractNode* Win32NativeHost::node(NodeId id) const noexcept {
const auto it = impl_->nodes.find(id); return it == impl_->nodes.end() ? nullptr : &it->second; }
std::vector<Win32ContractNode> Win32NativeHost::nodes() const { auto ord = impl_->preorder(); std::vector<Win32ContractNode> out; out.reserve(ord.size()); for (const auto* n : ord) out.push_back(*n);
return out; } std::span<const Win32CompositionVisual> Win32NativeHost::visuals() const noexcept { return impl_->visuals; } NodeId Win32NativeHost::hit_test(float x, float y) const {
return kova_scene_hit_test(impl_->scene, 0.0f, 0.0f, float(impl_->options.width), float(impl_->options.height), x, y, nullptr, nullptr, nullptr); } bool Win32NativeHost::set_virtual_ax_subtree(NodeId host_node, std::span<const KovaVirtualAxItemC> items) { return kova_scene_set_virtual_ax_subtree(impl_->scene, host_node, items.data(), uint32_t(items.size())); }
std::string Win32NativeHost::accessibility_tree_json() const {
return scene_read_json([&](char* b, size_t c) { return kova_scene_accessibility_json(impl_->scene, false, b, c); }); } std::string Win32NativeHost::agent_snapshot() const {
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_snapshot_json(impl_->scene, b, c); }); } std::string Win32NativeHost::agent_query(std::string_view r) const {
return scene_read_json([&](char* b, size_t c) { return kova_scene_agent_query_json(impl_->scene, r.data(), r.size(), b, c); }); } std::string Win32NativeHost::agent_act(std::string_view r) {
auto res = scene_read_json([&](char* b, size_t c) { return kova_scene_agent_act_json(impl_->scene, r.data(), r.size(), b, c); }); for (auto& [id, nd] : impl_->nodes) { impl_->sync_node_from_scene(id, nd); } return res;
} void Win32NativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> v) { (void)impl_->require_node(id); if (v) { const auto& b = impl_->edit_surfaces(); if (auto it = b.find(id); it != b.end() && it->second->gpu == v) return;
if (std::ranges::any_of(b, [&](const auto& e) { return e.second->gpu == v; })) throw std::invalid_argument("GpuViewHost is already mounted");
auto s = std::make_shared<Impl::ExternalSurface>(); s->gpu = std::move(v); impl_->replace_surface(id, std::move(s)); } else impl_->replace_surface(id, nullptr); impl_->sync_native_frame(); }
void Win32NativeHost::set_webview2_visual(NodeId id, Win32WebView2Binding fn) { (void)impl_->require_node(id); if (fn) {
auto s = std::make_shared<Impl::ExternalSurface>(); s->webview = std::move(fn); impl_->replace_surface(id, std::move(s)); } else impl_->replace_surface(id, nullptr); impl_->sync_native_frame(); }
std::vector<Win32Layer> Win32NativeHost::composition_layers() const { return impl_->composition_layers(); } ui::Hatch<ui::Win32View> Win32NativeHost::hatch(NodeId id) {
#ifdef _WIN32
HWND w = impl_->hwnd; if (id != kNoNode) { const auto it = impl_->editors.find(id); w = it == impl_->editors.end() ? nullptr : it->second.window; }
if (w && IsWindow(w)) { auto& k = impl_->hatch_keys[id]; if (!k.key()) k = impl_->hatches.publish<ui::Win32View>(reinterpret_cast<uintptr_t>(w)); return k; } impl_->revoke_hatch(id);
#else
(void)id;
#endif
return {}; } void Win32NativeHost::set_text_edit_state(NodeId id, Win32TextEditState st) { require(impl_->require_node(id).surface == Win32Surface::Input, "node is not an input");
if (st == Win32TextEditState{}) impl_->edit_states.erase(id); else impl_->edit_states.insert_or_assign(id, st);
impl_->reconcile_pending_text(id); } Win32TextEditState Win32NativeHost::text_edit_state(NodeId id) const { return impl_->text_edit_state(id); }
bool Win32NativeHost::human_editing(NodeId id) const { return impl_->human_editing(id); } bool Win32NativeHost::bind_native_editor(NodeId id, void* ed, void* tsf) {
#ifdef _WIN32
if (!ed) { if (!impl_->editors.erase(id)) return false; impl_->revoke_hatch(id); invalidate(); return true; } require(impl_->require_node(id).surface == Win32Surface::Input, "node is not an input");
const auto w = static_cast<HWND>(ed); if (!impl_->hwnd || !IsChild(impl_->hwnd, w) || !IsWindowUnicode(w) || GetWindowThreadProcessId(w, nullptr) != GetCurrentThreadId()) return false;
auto* ctx = static_cast<ITfContext*>(tsf); std::shared_ptr<ITfContext> ret; if (ctx) { ctx->AddRef(); ret.reset(ctx, [](ITfContext* v) { v->Release(); }); }
if (auto prev = impl_->editors.find(id); prev != impl_->editors.end() && prev->second.window != w) impl_->revoke_hatch(id); impl_->editors.insert_or_assign(id, Impl::NativeEditor{w, std::move(ret)}); invalidate(); return true;
#else
(void)id; (void)ed; (void)tsf; return false;
#endif
} bool Win32NativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> c) { const auto* s = node(id); if (!s || (s->primitive != PrimitiveKind::Canvas && s->primitive != PrimitiveKind::View) || (c && !c->complete())) return false;
if (auto it = impl_->text_inputs.find(id); it != impl_->text_inputs.end() && it->second == c) return true; if (c) impl_->text_inputs.insert_or_assign(id, std::move(c)); else impl_->text_inputs.erase(id);
#ifdef _WIN32
if (impl_->text_focus == id) (void)impl_->clear_text_focus(true);
#endif
return true; } bool Win32NativeHost::focus_text_input(NodeId id) {
#ifdef _WIN32
if (!id) { (void)impl_->clear_text_focus(true); return true; } const auto it = impl_->text_inputs.find(id);
if (it == impl_->text_inputs.end() || !impl_->hwnd || impl_->options.window_mode != Win32WindowMode::Interactive) return false; if (impl_->text_focus != id) { const auto c = it->second;
(void)impl_->clear_text_focus(true); impl_->text_context.Attach(new Win32TextContext(impl_->hwnd, impl_->scale(), c)); impl_->text_focus = id; } if (GetFocus() != impl_->hwnd) SetFocus(impl_->hwnd);
if (GetFocus() == impl_->hwnd && impl_->text_focus == id) { impl_->refresh_text_geometry(); return true; } if (impl_->text_focus == id) (void)impl_->clear_text_focus(false);
#else
(void)id;
#endif
return false; } bool Win32NativeHost::text_input_composing(NodeId id) const {
#ifdef _WIN32
return impl_->text_input_composing(id);
#else
(void)id; return false;
#endif
}
#ifdef _WIN32
ITfContextOwner* Win32NativeHost::text_input_context_owner(NodeId id) const noexcept { if (!impl_->text_context || impl_->text_focus != id || GetFocus() != impl_->hwnd) return nullptr; auto* o = impl_->text_context.Get(); o->AddRef(); return o; }
#endif
void Win32NativeHost::animate(NodeId id, PropertyId prop, float target) { require(std::isfinite(target), "invalid Win32 spring target"); const float cur = impl_->property_value(impl_->require_node(id), prop);
const auto it = std::find_if(impl_->transitions.begin(), impl_->transitions.end(), [&](const Win32Transition& t) { return t.node_id == id && t.property == prop; }); if (it != impl_->transitions.end()) { it->spring.set_target(target); return; }
impl_->transitions.push_back({id, prop, Win32Spring{cur, 0, target, 220, 26}}); } size_t Win32NativeHost::step_animations(uint32_t steps) { if (impl_->transitions.empty()) return 0;
for (uint32_t s = 0; s < steps; ++s) { for (auto& t : impl_->transitions) { (void)step_win32_spring(t.spring); if (auto it = impl_->nodes.find(t.node_id); it != impl_->nodes.end()) impl_->set_property_value(it->second, t.property, t.spring.value);
} } impl_->rebuild_visuals(false); impl_->sync_native_frame(); return size_t(std::count_if(impl_->transitions.begin(), impl_->transitions.end(), [](const Win32Transition& t) { return !t.spring.settled(); })); }
std::vector<Win32Transition> Win32NativeHost::transitions() const { return impl_->transitions; } void Win32NativeHost::clear_animations() noexcept { impl_->transitions.clear(); }
const Win32FrameStats& Win32NativeHost::last_frame() const noexcept { return impl_->frame; } uint64_t Win32NativeHost::total_frames() const noexcept { return impl_->frames; }
uint64_t Win32NativeHost::total_operations() const noexcept { return impl_->operations; } bool Win32NativeHost::create_window() {
#ifdef _WIN32
return impl_->create_native_window();
#else
return false;
#endif
} void Win32NativeHost::close_window() noexcept {
#ifdef _WIN32
impl_->close_native_window();
#else
impl_->end_session_locked();
#endif
} bool Win32NativeHost::window_created() const noexcept {
#ifdef _WIN32
std::lock_guard lk(impl_->hwnd_mu); return impl_->native_window_created;
#else
return false;
#endif
} void* Win32NativeHost::native_window_handle() const noexcept {
#ifdef _WIN32
std::lock_guard lk(impl_->hwnd_mu); return reinterpret_cast<void*>(impl_->hwnd);
#else
return nullptr;
#endif
} bool Win32NativeHost::show_window(int cmd) noexcept {
#ifdef _WIN32
if (!impl_->hwnd) return false; const auto pol = win32_window_policy(impl_->options.window_mode); if (pol.extended_style) { const UINT vis = pol.show_command(cmd) == SW_HIDE ? SWP_HIDEWINDOW : SWP_SHOWWINDOW;
if (!SetWindowPos(impl_->hwnd, nullptr, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | vis)) return false; } else ShowWindow(impl_->hwnd, cmd); UpdateWindow(impl_->hwnd); return true;
#else
(void)cmd; return false;
#endif
} int Win32NativeHost::pump_messages(bool block) {
#ifdef _WIN32
MSG m{}; if (!impl_->hwnd) return PeekMessageW(&m, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE) ? (g_win32_thread_state.quit_pending = false, kWin32PumpQuit) : 0; if (block) { const BOOL r = GetMessageW(&m, nullptr, 0, 0); if (r <= 0) return r == 0 ? (g_win32_thread_state.quit_pending = false, kWin32PumpQuit) : -1; TranslateMessage(&m); DispatchMessageW(&m); return 1; } int c = 0; while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
if (m.message == WM_QUIT) { g_win32_thread_state.quit_pending = false; return kWin32PumpQuit; } TranslateMessage(&m); DispatchMessageW(&m); ++c; } return c;
#else
(void)block; return std::exchange(g_win32_thread_state.quit_pending, false) ? kWin32PumpQuit : 0;
#endif
} bool Win32NativeHost::dwm_backdrop_applied() const noexcept {
#ifdef _WIN32
return impl_->backdrop_applied;
#else
return false;
#endif
} void Win32NativeHost::invalidate() {
#ifdef _WIN32
if (impl_->hwnd) InvalidateRect(impl_->hwnd, nullptr, FALSE);
#endif
} 
bool Win32NativeHost::open_lifecycle_session() { impl_->begin_session(); return true; }
void Win32NativeHost::close_lifecycle_session() noexcept { impl_->end_session_locked(); }
bool Win32NativeHost::lifecycle_active() const noexcept { return impl_->session_open.load(); }
uint64_t Win32NativeHost::window_generation() const noexcept { return impl_->win_gen.load(); }
bool Win32NativeHost::wake_window(uint64_t gen) noexcept { if (!impl_->session_open.load()) { ++impl_->stale_drops; return false; } const uint64_t cur = impl_->win_gen.load(); if (gen && gen != cur) { ++impl_->stale_drops; return false; }
#ifdef _WIN32
std::lock_guard hwnd_lk(impl_->hwnd_mu);
#endif
std::lock_guard ev_lk(impl_->ev_mu); if (!impl_->session_open.load()) { ++impl_->stale_drops; return false; } const uint64_t live = impl_->win_gen.load(); if (gen && gen != live) { ++impl_->stale_drops; return false; } if (impl_->wake_inflight.load()) return true; if (impl_->ev_q.size() + 2 > 256 || consume_wake_post_fail(this)) return false;
#ifdef _WIN32
if (impl_->hwnd && !PostMessageW(impl_->hwnd, kWin32WakeMsg, WPARAM(live), 0)) return false;
#endif
impl_->ev_q.push_back({Win32EventKind::Wake, live}); impl_->ev_q.push_back({Win32EventKind::FrameOpportunity, live}); impl_->wake_inflight.store(true); return true; }
void Win32NativeHost::handle_client_resize_px(uint32_t pw, uint32_t ph, bool min_f) { impl_->on_client_resize_px(pw, ph, min_f); } void Win32NativeHost::handle_dpi_changed(uint32_t nd, uint32_t pw, uint32_t ph) { impl_->on_dpi_change(nd, pw, ph); }
void Win32NativeHost::inject_focus(bool foc) { if (!foc) impl_->captured = false; impl_->push_ev({foc ? Win32EventKind::Focus : Win32EventKind::Blur, impl_->win_gen.load()}); }
void Win32NativeHost::inject_key(uint32_t vk, bool dn) { impl_->push_ev({dn ? Win32EventKind::KeyDown : Win32EventKind::KeyUp, impl_->win_gen.load(), 0, 0, impl_->scale(), 0, 0, 0, 0, impl_->dpi, vk}); }
void Win32NativeHost::inject_pointer_px(float px, float py, bool dn, bool up) { if (dn) impl_->captured = true; if (up) impl_->captured = false; impl_->push_ev({Win32EventKind::Pointer, impl_->win_gen.load(), px / impl_->scale(), py / impl_->scale(), impl_->scale()}); }
void Win32NativeHost::request_close_event() {
#ifdef _WIN32
if (impl_->hwnd && GetCapture() == impl_->hwnd) ReleaseCapture();
#endif
impl_->captured = false; impl_->push_ev({Win32EventKind::CloseRequested, impl_->win_gen.load()}); }
std::optional<Win32DesktopEvent> Win32NativeHost::next_desktop_event() { if (!impl_->session_open.load()) return std::nullopt; std::lock_guard lk(impl_->ev_mu); if (impl_->ev_q.empty()) return std::nullopt; auto e = impl_->ev_q.front(); impl_->ev_q.pop_front(); if (e.kind == Win32EventKind::FrameOpportunity && std::none_of(impl_->ev_q.begin(), impl_->ev_q.end(), [](const Win32DesktopEvent& q) { return q.kind == Win32EventKind::FrameOpportunity; })) impl_->wake_inflight.store(false); return e; }
ui::GpuViewport Win32NativeHost::surface_viewport() const noexcept { return ui::GpuViewport::from_logical(float(impl_->options.width), float(impl_->options.height), impl_->scale()); }
uint64_t Win32NativeHost::coalesced_resize_count() const noexcept { return impl_->coalesced_rsz.load(); }
uint64_t Win32NativeHost::stale_callback_drops() const noexcept { return impl_->stale_drops.load(); }
bool Win32NativeHost::pointer_captured() const noexcept { return impl_->captured; }
uint32_t Win32NativeHost::active_interactive_windows() noexcept { return g_win32_thread_state.interactive_count; }
bool Win32NativeHost::quit_posted() noexcept { return g_win32_thread_state.quit_posted; } namespace { constexpr bool valid_win32_dpi(uint32_t dpi) noexcept { return dpi >= 48u && dpi <= 960u; }
template <class R, class Fn> R win32_abi_guard(R fallback, Fn&& fn) noexcept { try { return std::forward<Fn>(fn)(); } catch (...) { return fallback; } } template <class Fn> void win32_abi_guard_void(Fn&& fn) noexcept { try { std::forward<Fn>(fn)(); } catch (...) {} }
template <class R, class Fn> R win32_abi_host_call(void* h, R fallback, Fn&& fn) noexcept { return h ? win32_abi_guard(fallback, [&]() -> R { return std::forward<Fn>(fn)(*static_cast<Win32NativeHost*>(h)); }) : fallback; }
template <class R, class Fn> R win32_abi_host_call(const void* h, R fallback, Fn&& fn) noexcept { return h ? win32_abi_guard(fallback, [&]() -> R { return std::forward<Fn>(fn)(*static_cast<const Win32NativeHost*>(h)); }) : fallback; }
template <class Fn> void win32_abi_host_void(void* h, Fn&& fn) noexcept { if (h) win32_abi_guard_void([&]() { std::forward<Fn>(fn)(*static_cast<Win32NativeHost*>(h)); }); } } extern "C" {
void* kova_win32_desktop_new(uint32_t w, uint32_t h, uint32_t d, bool acc) { return win32_abi_guard<void*>(nullptr, [&]() -> void* { return valid_win32_dpi(d) ? new Win32NativeHost({.width = w, .height = h, .dpi = d, .window_mode = acc ? Win32WindowMode::Accessory : Win32WindowMode::Interactive}) : nullptr; }); }
void kova_win32_desktop_free(void* h) { if (!h) return; win32_abi_guard_void([&]() { delete static_cast<Win32NativeHost*>(h); }); }
bool kova_win32_desktop_open(void* h) { return win32_abi_host_call<bool>(h, false, [](Win32NativeHost& host) { return host.open_lifecycle_session(); }); } void kova_win32_desktop_close(void* h) { win32_abi_host_void(h, [](Win32NativeHost& host) { host.close_window(); }); } void kova_win32_desktop_request_close(void* h) { win32_abi_host_void(h, [](Win32NativeHost& host) { host.request_close_event(); }); } int32_t kova_win32_desktop_pump(void* h, bool block) { return win32_abi_host_call<int32_t>(h, -1, [block](Win32NativeHost& host) { return int32_t(host.pump_messages(block)); }); }
uint64_t kova_win32_desktop_gen(const void* h) { return win32_abi_host_call<uint64_t>(h, 0u, [](const Win32NativeHost& host) { return host.window_generation(); }); }
bool kova_win32_desktop_wake(void* h, uint64_t g) { return win32_abi_host_call<bool>(h, false, [g](Win32NativeHost& host) { return host.wake_window(g); }); }
void kova_win32_desktop_resize_px(void* h, uint32_t pw, uint32_t ph, bool m) { win32_abi_host_void(h, [=](Win32NativeHost& host) { host.handle_client_resize_px(pw, ph, m); }); }
void kova_win32_desktop_dpi(void* h, uint32_t nd, uint32_t pw, uint32_t ph) { if (!valid_win32_dpi(nd)) return; win32_abi_host_void(h, [=](Win32NativeHost& host) { host.handle_dpi_changed(nd, pw, ph); }); }
void kova_win32_desktop_focus(void* h, bool f) { win32_abi_host_void(h, [f](Win32NativeHost& host) { host.inject_focus(f); }); } void kova_win32_desktop_key(void* h, uint32_t vk, bool dn) { win32_abi_host_void(h, [=](Win32NativeHost& host) { host.inject_key(vk, dn); }); }
void kova_win32_desktop_ptr_px(void* h, float px, float py, bool dn, bool up) { win32_abi_host_void(h, [=](Win32NativeHost& host) { host.inject_pointer_px(px, py, dn, up); }); }
int32_t kova_win32_desktop_next(void* h, float* lx, float* ly, int32_t* lw, int32_t* lh, uint32_t* pw, uint32_t* ph, float* sc) { return win32_abi_host_call<int32_t>(h, -1, [=](Win32NativeHost& host) -> int32_t { auto e = host.next_desktop_event(); { std::lock_guard lk(g_wake_fail_mu); if (auto it = g_host_hooks.find(&host); it != g_host_hooks.end()) it->second.last_ev_dpi = e ? e->dpi : 0u; } if (!e) return -1; if (lx) *lx = e->logical_x; if (ly) *ly = e->logical_y; if (lw) *lw = e->logical_w; if (lh) *lh = e->logical_h; if (pw) *pw = e->physical_w; if (ph) *ph = e->physical_h; if (sc) *sc = e->scale; return int32_t(e->kind); }); }
void kova_win32_desktop_surface(const void* h, uint32_t* pw, uint32_t* ph, float* sc) { const auto v = win32_abi_host_call<ui::GpuViewport>(h, ui::GpuViewport{}, [](const Win32NativeHost& host) { return host.surface_viewport(); }); if (pw) *pw = v.pixel_width; if (ph) *ph = v.pixel_height; if (sc) *sc = v.scale; }
uint64_t kova_win32_desktop_coalesced(const void* h) { return win32_abi_host_call<uint64_t>(h, 0u, [](const Win32NativeHost& host) { return host.coalesced_resize_count(); }); } uint64_t kova_win32_desktop_stale_drops(const void* h) { return win32_abi_host_call<uint64_t>(h, 0u, [](const Win32NativeHost& host) { return host.stale_callback_drops(); }); } bool kova_win32_desktop_captured(const void* h) { return win32_abi_host_call<bool>(h, false, [](const Win32NativeHost& host) { return host.pointer_captured(); }); } uint32_t kova_win32_desktop_active_cnt(void) { return win32_abi_guard<uint32_t>(0u, []() { return Win32NativeHost::active_interactive_windows(); }); }
bool kova_win32_desktop_quit_posted(void) { return win32_abi_guard<bool>(false, []() { return Win32NativeHost::quit_posted(); }); } void kova_win32_desktop_fail_next_wake_post(void* h, bool fail) { if (!h) return; std::lock_guard lk(g_wake_fail_mu); if (auto it = g_host_hooks.find(static_cast<const Win32NativeHost*>(h)); it != g_host_hooks.end()) it->second.fail_wake = fail; } void kova_win32_desktop_deliver_wake_msg(void* h, uint64_t g) { if (!h) return; win32_abi_guard_void([&]() { if (auto* hk = get_host_hooks(static_cast<const Win32NativeHost*>(h))) hk->on_wake_msg(g); }); } void kova_win32_desktop_dpi_sync_resize(void* h, uint32_t nd, uint32_t pw, uint32_t ph, bool sep) { if (!h) return; win32_abi_guard_void([&]() { if (auto* hk = get_host_hooks(static_cast<const Win32NativeHost*>(h))) hk->on_dpi_msg_test(nd, pw, ph, sep); }); } uint32_t kova_win32_desktop_dpi_value(const void* h) { return win32_abi_host_call<uint32_t>(h, 0u, [](const Win32NativeHost& host) { return host.dpi(); }); } uint32_t kova_win32_desktop_last_ev_dpi(const void* h) { if (!h) return 0u; std::lock_guard lk(g_wake_fail_mu); const auto it = g_host_hooks.find(static_cast<const Win32NativeHost*>(h)); return it == g_host_hooks.end() ? 0u : it->second.last_ev_dpi; } } }
