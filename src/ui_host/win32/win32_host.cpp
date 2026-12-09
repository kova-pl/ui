#include "kova/ui/accessibility_json.hpp"
#include "kova/ui_host/win32_host.hpp"
#include "kova/ui_host/host_scene_core.hpp"

#include "kova/ui/paint_color.hpp"
#include "kova/ui/sim_window.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <locale>
#include <mutex>
#include <ranges>
#include <sstream>
#include <stdexcept>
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
#include <dxgi1_2.h>
#include <dcomp.h>
#include <dwmapi.h>
#include "../../ui/prepared_text_dwrite.hpp"
#include <imm.h>
#include <msctf.h>
#include <wrl/client.h>
#include "win32_transfer.hpp"
#include "win32_accessibility.hpp"

// The Windows SDK declares this interface. Some MinGW headers omit it.
#ifndef __ITfContextOwner_INTERFACE_DEFINED__
struct ITfContextOwner : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetACPFromPoint(const POINT*, DWORD, LONG*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTextExt(LONG, LONG, RECT*, BOOL*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetScreenExt(RECT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetWnd(HWND*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAttribute(REFGUID, VARIANT*) = 0;
};
#endif

#ifndef DWMWA_SYSTEMBACKDROP_TYPE
#define DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMSBT_AUTO
#define DWMSBT_AUTO 0
#endif
#ifndef DWMSBT_NONE
#define DWMSBT_NONE 1
#endif
#ifndef DWMSBT_MAINWINDOW
#define DWMSBT_MAINWINDOW 2
#endif
#ifndef DWMSBT_TRANSIENTWINDOW
#define DWMSBT_TRANSIENTWINDOW 3
#endif
#ifndef DWMSBT_TABBEDWINDOW
#define DWMSBT_TABBEDWINDOW 4
#endif
#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02e0
#endif
#endif

namespace kova::ui_host {
namespace {

using kova::ui::kNoNode;
using kova::view_backend::BOUNDARY_REPAINT_LAYER;


void require(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(message);
}

bool finite_rect(Rect rect) noexcept {
    return std::isfinite(rect.x) && std::isfinite(rect.y) &&
           std::isfinite(rect.w) && std::isfinite(rect.h);
}

bool finite_composite(const KovaMountComposite& composite) noexcept {
    return HostSceneCore::valid_composite(composite);
}

bool finite_paint(const KovaMountPaint& paint) noexcept {
    return HostSceneCore::valid_paint(paint);
}

WinBackdrop checked_backdrop(uint32_t value) {
    require(value <= static_cast<uint32_t>(WinBackdrop::MicaAlt), "unknown WinBackdrop value");
    return static_cast<WinBackdrop>(value);
}

struct Utf8Scalar {
    uint32_t value;
    size_t bytes;
};

Utf8Scalar decode_scalar(std::string_view input) noexcept {
    const auto lead = static_cast<uint8_t>(input.front());
    if (lead < 0x80) return {lead, 1};
    constexpr Utf8Scalar replacement{0xfffd, 1};
    if (lead < 0xc2 || lead > 0xf4) return replacement;
    const size_t length = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    uint32_t scalar = lead & (0x7fu >> length);
    size_t consumed = 1;
    for (size_t index = 1; index < length; ++index) {
        if (index >= input.size()) return {0xfffd, consumed};
        const auto byte = static_cast<uint8_t>(input[index]);
        if ((byte & 0xc0) != 0x80) return {0xfffd, consumed};
        scalar = (scalar << 6) | (byte & 0x3f);
        ++consumed;
    }
    constexpr uint32_t minimum[] = {0, 0x80, 0x800, 0x10000};
    if (scalar < minimum[length - 1] || scalar > 0x10ffff ||
        (scalar >= 0xd800 && scalar <= 0xdfff)) {
        return {0xfffd, length};
    }
    return {scalar, length};
}

void json_string(std::ostream& out, std::string_view value) {
    HostSceneCore::write_json_string(out, value);
}

DirtyTier dirty_tier_for(uint8_t opcode) {
    return HostSceneCore::dirty_tier_for(opcode);
}

#ifdef _WIN32
template <class T>
void release_com(T*& value) noexcept {
    if (value != nullptr) value->Release();
    value = nullptr;
}

using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);

UINT window_dpi(HWND window) noexcept {
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    const auto get_dpi = user32 == nullptr
                             ? nullptr
                             : reinterpret_cast<GetDpiForWindowFn>(
                                   GetProcAddress(user32, "GetDpiForWindow"));
    UINT dpi = get_dpi != nullptr ? get_dpi(window) : 0;
    if (dpi == 0) {
        const HDC dc = GetDC(window);
        if (dc != nullptr) {
            dpi = static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX));
            ReleaseDC(window, dc);
        }
    }
    return dpi == 0 ? kWin32BaseDpi : std::clamp(dpi, 48u, 960u);
}

void enable_per_monitor_dpi_awareness() noexcept {
    const HMODULE user32 = GetModuleHandleW(L"user32.dll");
    const auto set_context = user32 == nullptr
                                 ? nullptr
                                 : reinterpret_cast<SetProcessDpiAwarenessContextFn>(
                                       GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_context != nullptr) {
        (void)set_context(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
    }
}
#endif

#ifdef _WIN32
constexpr wchar_t kRichInputProperty[] = L"Kova.RichInput";

ui::ModMask input_modifiers() {
    using kova::view_backend::Modifier;
    return ((GetKeyState(VK_SHIFT) < 0) ? Modifier::Shift : 0) |
           ((GetKeyState(VK_CONTROL) < 0) ? Modifier::Control : 0) |
           ((GetKeyState(VK_MENU) < 0) ? Modifier::Alt : 0) |
           ((GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0) ? Modifier::Meta : 0) |
           ((GetKeyState(VK_CAPITAL) & 1) ? Modifier::CapsLock : 0);
}

ui::PhysicalKey physical_key(LPARAM flags) {
    // Set-1 make codes and their E0 variants, expressed as HID usages.
    const auto scan = (flags >> 16) & 0x7f;
    if (flags & (1L << 24)) {
        switch (scan) {
        case 0x1c: return ui::PhysicalKey::NumpadEnter;
        case 0x1d: return ui::PhysicalKey::ControlRight;
        case 0x35: return ui::PhysicalKey::NumpadDivide;
        case 0x37: return ui::PhysicalKey::PrintScreen;
        case 0x38: return ui::PhysicalKey::AltRight;
        case 0x47: return ui::PhysicalKey::Home;
        case 0x48: return ui::PhysicalKey::ArrowUp;
        case 0x49: return ui::PhysicalKey::PageUp;
        case 0x4b: return ui::PhysicalKey::ArrowLeft;
        case 0x4d: return ui::PhysicalKey::ArrowRight;
        case 0x4f: return ui::PhysicalKey::End;
        case 0x50: return ui::PhysicalKey::ArrowDown;
        case 0x51: return ui::PhysicalKey::PageDown;
        case 0x52: return ui::PhysicalKey::Insert;
        case 0x53: return ui::PhysicalKey::Delete;
        case 0x5b: return ui::PhysicalKey::MetaLeft;
        case 0x5c: return ui::PhysicalKey::MetaRight;
        case 0x5d: return ui::PhysicalKey::ContextMenu;
        default: return ui::PhysicalKey::Unknown;
        }
    }
    constexpr uint8_t usages[] = {
        0,41,30,31,32,33,34,35,36,37,38,39,45,46,42,43,
        20,26,8,21,23,28,24,12,18,19,47,48,40,224,4,22,
        7,9,10,11,13,14,15,51,52,53,225,49,29,27,6,25,
        5,17,16,54,55,56,229,85,226,44,57,58,59,60,61,62,
        63,64,65,66,67,83,71,95,96,97,86,92,93,94,87,89,
        90,91,98,99,0,0,100,68,69,
    };
    return scan < std::size(usages) ? static_cast<ui::PhysicalKey>(usages[scan]) : ui::PhysicalKey::Unknown;
}

ui::Key logical_key(WPARAM key, LPARAM flags) {
    using enum ui::Key;
    switch (key) {
    case VK_RETURN: return Enter;
    case VK_TAB: return Tab;
    case VK_ESCAPE: return Escape;
    case VK_BACK: return Backspace;
    case VK_DELETE: return Delete;
    case VK_INSERT: return Insert;
    case VK_HOME: return Home;
    case VK_END: return End;
    case VK_PRIOR: return PageUp;
    case VK_NEXT: return PageDown;
    case VK_LEFT: return ArrowLeft;
    case VK_RIGHT: return ArrowRight;
    case VK_UP: return ArrowUp;
    case VK_DOWN: return ArrowDown;
    case VK_SHIFT: return Shift;
    case VK_CONTROL: return Control;
    case VK_MENU: return Alt;
    case VK_LWIN: case VK_RWIN: return Meta;
    case VK_CAPITAL: return CapsLock;
    default: break;
    }
    if (key >= VK_F1 && key <= VK_F12)
        return static_cast<ui::Key>(static_cast<uint32_t>(F1) + key - VK_F1);
    BYTE state[256]{};
    if (!GetKeyboardState(state)) return Unknown;
    if (!(state[VK_RMENU] & 0x80)) {
        state[VK_MENU] = 0;
        state[VK_CONTROL] = 0;
    }
    wchar_t text[8]{};
    // Flag 4 keeps keyboard/dead-key state available for TranslateMessage.
    const int count = ToUnicodeEx(static_cast<UINT>(key), (flags >> 16) & 0xff,
        state, text, static_cast<int>(std::size(text)), 4, GetKeyboardLayout(0));
    if (!count || text[0] < 0x20) return Unknown;
    uint32_t scalar = text[0];
    if (count >= 2 && scalar >= 0xd800 && scalar <= 0xdbff && text[1] >= 0xdc00 && text[1] <= 0xdfff)
        scalar = 0x10000 + ((scalar - 0xd800) << 10) + (text[1] - 0xdc00);
    return static_cast<ui::Key>(scalar);
}

bool set_input_cursor(ui::CursorStyle style) {
    using enum ui::CursorStyle;
    const wchar_t* name = nullptr;
    switch (style) {
    case Auto: return false;
    case Default: name = MAKEINTRESOURCEW(32512); break; // IDC_ARROW
    case IBeam: name = MAKEINTRESOURCEW(32513); break; // IDC_IBEAM
    case Pointer: case Grab: name = MAKEINTRESOURCEW(32649); break; // IDC_HAND
    case Crosshair: name = MAKEINTRESOURCEW(32515); break; // IDC_CROSS
    case ResizeEW: name = MAKEINTRESOURCEW(32644); break; // IDC_SIZEWE
    case ResizeNS: name = MAKEINTRESOURCEW(32645); break; // IDC_SIZENS
    case Grabbing: name = MAKEINTRESOURCEW(32646); break; // IDC_SIZEALL
    case NotAllowed: name = MAKEINTRESOURCEW(32648); break; // IDC_NO
    }
    if (!name) return false;
    const auto cursor = LoadCursorW(nullptr, name);
    if (!cursor) return false;
    SetCursor(cursor);
    return true;
}

struct WinRichInput {
    std::weak_ptr<ui::SimWindow> scene;
    POINT point{};
    POINT last_click{};
    DWORD click_time = 0;
    ui::PointerButton click_button = ui::PointerButton::None;
    uint8_t clicks = 0;
    bool tracking = false;
    uint32_t consumed_scan = 0;

    bool key(ui::SimWindow& target, WPARAM value, LPARAM flags, uint64_t time, NodeId focus) {
        return target.key_event({logical_key(value, flags), physical_key(flags), input_modifiers(),
                                 (flags & (1L << 30)) != 0, time}, false, focus);
    }

    std::optional<LRESULT> event(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                                 float scale, bool pretranslated, NodeId focus) {
        const auto target = scene.lock();
        if (!target) return {};
        const auto mods = input_modifiers();
        const auto time = static_cast<DWORD>(GetMessageTime());
        const auto scan = static_cast<uint32_t>((lparam >> 16) & 0x1ff);
        if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
            consumed_scan = 0;
            if (!pretranslated && key(*target, wparam, lparam, time, focus)) {
                consumed_scan = scan;
                return 0;
            }
            return {};
        }
        if (message == WM_CHAR || message == WM_SYSCHAR || message == WM_DEADCHAR || message == WM_SYSDEADCHAR)
            return consumed_scan && consumed_scan == scan ? std::optional<LRESULT>{0} : std::nullopt;

        using enum ui::PointerKind;
        using Button = ui::PointerButton;
        ui::PointerKind kind = Move;
        Button button = Button::None;
        switch (message) {
        case WM_MOUSEMOVE: {
            if (!tracking) {
                TRACKMOUSEEVENT request{sizeof(TRACKMOUSEEVENT), TME_LEAVE, window, 0};
                tracking = TrackMouseEvent(&request) != FALSE;
            }
            break;
        }
        case WM_SETCURSOR: {
            if (LOWORD(lparam) != HTCLIENT) return {};
            POINT cursor{};
            if (!GetCursorPos(&cursor) || !ScreenToClient(window, &cursor)) return {};
            return set_input_cursor(target->cursor_at(cursor.x / scale, cursor.y / scale))
                ? std::optional<LRESULT>{TRUE} : std::nullopt;
        }
        case WM_MOUSELEAVE: kind = Leave; tracking = false; break;
        case WM_CAPTURECHANGED: case WM_CANCELMODE: case WM_KILLFOCUS:
            if (!target->has_pointer_capture()) return {};
            kind = Cancel;
            break;
        case WM_LBUTTONDOWN: kind = Down; button = Button::Primary; break;
        case WM_LBUTTONUP: kind = Up; button = Button::Primary; break;
        case WM_RBUTTONDOWN: kind = Down; button = Button::Secondary; break;
        case WM_RBUTTONUP: kind = Up; button = Button::Secondary; break;
        case WM_MBUTTONDOWN: kind = Down; button = Button::Middle; break;
        case WM_MBUTTONUP: kind = Up; button = Button::Middle; break;
        case WM_XBUTTONDOWN:
            kind = Down;
            button = GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? Button::Back : Button::Forward;
            break;
        case WM_XBUTTONUP:
            kind = Up;
            button = GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? Button::Back : Button::Forward;
            break;
        case WM_CONTEXTMENU: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: break;
        default: return {};
        }
        if (message == WM_CONTEXTMENU && lparam == -1)
            return target->context_menu(focus) ? std::optional<LRESULT>{0} : std::nullopt;
        if (kind != Leave && kind != Cancel) {
            point = {GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            if (message == WM_CONTEXTMENU || message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL)
                ScreenToClient(window, &point);
        }
        const auto x = point.x / scale;
        const auto y = point.y / scale;
        if (message == WM_CONTEXTMENU)
            return target->context_menu(x, y) ? std::optional<LRESULT>{0} : std::nullopt;
        if (message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL) {
            const auto delta = GET_WHEEL_DELTA_WPARAM(wparam) / float(WHEEL_DELTA);
            return target->wheel_event(x, y, {message == WM_MOUSEHWHEEL ? delta : 0,
                message == WM_MOUSEWHEEL ? -delta : 0, false, ui::WheelPhase::None, mods})
                ? std::optional<LRESULT>{0} : std::nullopt;
        }
        if (kind == Down) {
            const bool consecutive = click_button == button && time - click_time <= GetDoubleClickTime() &&
                std::abs(point.x - last_click.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                std::abs(point.y - last_click.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
            clicks = consecutive ? static_cast<uint8_t>(std::min(255, clicks + 1)) : 1;
            click_button = button;
            click_time = time;
            last_click = point;
        }
        const uint8_t count = (kind == Down || kind == Up) && click_button == button ? clicks : 0;
        const bool handled = target->pointer_event({kind, x, y, button, count, mods, time});
        if (scene.lock() == target) {
            if (kind == Down && target->has_pointer_capture() && IsWindow(window)) SetCapture(window);
            if (!target->has_pointer_capture() && GetCapture() == window) ReleaseCapture();
        }
        if (handled && message == WM_RBUTTONUP) {
            target->context_menu(x, y);
            return 0;
        }
        return handled ? std::optional<LRESULT>{message == WM_XBUTTONDOWN || message == WM_XBUTTONUP} : std::nullopt;
    }
};

using WinInputBinding = std::shared_ptr<WinRichInput>;
WinInputBinding win_input(HWND window) {
    auto* binding = static_cast<WinInputBinding*>(GetPropW(window, kRichInputProperty));
    return binding ? *binding : nullptr;
}

void refresh_input_cursor(HWND window) {
    if (!window || !win_input(window)) return;
    POINT cursor{};
    if (!GetCursorPos(&cursor)) return;
    const auto hovered = WindowFromPoint(cursor);
    if (hovered == window || IsChild(window, hovered) || GetCapture() == window)
        SendMessageW(window, WM_SETCURSOR, reinterpret_cast<WPARAM>(window), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

bool handle_transfer_input(HWND window, UINT message, WPARAM buttons, LPARAM position,
                           float scale, const WinInputBinding& input) {
    auto* state = detail::WinTransferState::find(window);
    if (!state) return false;
    if (message == WM_LBUTTONDOWN) {
        state->down = POINT{GET_X_LPARAM(position), GET_Y_LPARAM(position)};
    } else if (message == WM_LBUTTONUP || message == WM_CANCELMODE || message == WM_CAPTURECHANGED) {
        state->down.reset();
    }
    if (message != WM_MOUSEMOVE || !(buttons & MK_LBUTTON) || !state->down || !state->pending_drag)
        return false;
    const POINT point{GET_X_LPARAM(position), GET_Y_LPARAM(position)};
    if (std::abs(point.x - state->down->x) < GetSystemMetrics(SM_CXDRAG) &&
        std::abs(point.y - state->down->y) < GetSystemMetrics(SM_CYDRAG)) return false;
    detail::OleApartment apartment;
    if (!apartment) return false;
    auto data = std::move(state->pending_drag);
    state->down.reset();
    if (const auto scene = input ? input->scene.lock() : nullptr; scene && scene->has_pointer_capture())
        scene->pointer_event({ui::PointerKind::Cancel, point.x / scale, point.y / scale});
    if (GetCapture() == window) ReleaseCapture();
    if (!IsWindow(window)) return true;
    Microsoft::WRL::ComPtr<IDropSource> source;
    source.Attach(new detail::NativeDropSource);
    DWORD effect = DROPEFFECT_NONE;
    (void)DoDragDrop(data.Get(), source.Get(), DROPEFFECT_COPY, &effect);
    return true;
}

thread_local const MSG* translated_key = nullptr;
void dispatch_with_input(const MSG& message, const WinInputBinding& input, NodeId focus) {
    const auto scene = input ? input->scene.lock() : nullptr;
    const bool rich_key = scene && (message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN);
    if (rich_key) {
        try {
            input->consumed_scan = 0;
            if (input->key(*scene, message.wParam, message.lParam, message.time, focus)) return;
        } catch (...) {}
    }
    TranslateMessage(&message);
    const auto* previous = std::exchange(translated_key, rich_key ? &message : nullptr);
    DispatchMessageW(&message);
    translated_key = previous;
}
#endif

} // namespace

#ifdef _WIN32
static_assert(dwm_system_backdrop_type(WinBackdrop::Mica) == DWMSBT_MAINWINDOW);
static_assert(dwm_system_backdrop_type(WinBackdrop::MicaAlt) == DWMSBT_TABBEDWINDOW);
#endif

Win32Surface win32_surface(PrimitiveKind primitive) noexcept {
    switch (primitive) {
    case PrimitiveKind::View: return Win32Surface::View;
    case PrimitiveKind::Text: return Win32Surface::Text;
    case PrimitiveKind::Image: return Win32Surface::Image;
    case PrimitiveKind::Scroll: return Win32Surface::Scroll;
    case PrimitiveKind::VirtualList: return Win32Surface::VirtualList;
    case PrimitiveKind::Input: return Win32Surface::Input;
    case PrimitiveKind::Canvas: return Win32Surface::Canvas;
    case PrimitiveKind::Overlay: return Win32Surface::Overlay;
    }
    return Win32Surface::View;
}

std::string_view win32_surface_name(Win32Surface surface) noexcept {
    switch (surface) {
    case Win32Surface::View: return "View";
    case Win32Surface::Text: return "Text";
    case Win32Surface::Image: return "Image";
    case Win32Surface::Scroll: return "Scroll";
    case Win32Surface::VirtualList: return "VirtualList";
    case Win32Surface::Input: return "Input";
    case Win32Surface::Canvas: return "Canvas";
    case Win32Surface::Overlay: return "Overlay";
    }
    return "Unknown";
}

std::string_view win32_role_name(Role role) noexcept {
    return ui::role_name(role);
}

Win32UiaRole win32_uia_role(Role role) noexcept {
    switch (role) {
    case Role::None: return {50033, "Pane", 0};
    case Role::Group: return {50026, "Group", 0};
    case Role::Heading: return {50020, "Text", 1};
    case Role::Paragraph:
    case Role::Text: return {50020, "Text", 0};
    case Role::Button: return {50000, "Button", 0};
    case Role::Link: return {50005, "Hyperlink", 0};
    case Role::Image: return {50006, "Image", 0};
    case Role::List: return {50008, "List", 0};
    case Role::ListItem: return {50007, "ListItem", 0};
    case Role::Option: return {50007, "ListItem", 0};
    case Role::TextBox: return {50004, "Edit", 0};
    case Role::Dialog: return {50032, "Window", 0};
    case Role::Status: return {50017, "StatusBar", 0};
    case Role::Menu: return {50009, "Menu", 0};
    case Role::MenuItem: return {50011, "MenuItem", 0};
    case Role::TabList: return {50018, "Tab", 0};
    case Role::Tab: return {50019, "TabItem", 0};
    case Role::TabPanel: return {50033, "Pane", 0};
    case Role::Tree: return {50023, "Tree", 0};
    case Role::TreeItem: return {50024, "TreeItem", 0};
    case Role::Table: return {50036, "Table", 0};
    case Role::Row:
    case Role::Cell: return {50029, "DataItem", 0};
    case Role::ColumnHeader: return {50035, "HeaderItem", 0};
    case Role::Separator: return {50038, "Separator", 0};
    }
    return {50033, "Pane", 0};
}

std::u16string utf8_to_utf16(std::string_view utf8) {
    std::u16string output;
    output.reserve(utf8.size());
    while (!utf8.empty()) {
        const auto scalar = decode_scalar(utf8);
        utf8.remove_prefix(std::min(scalar.bytes, utf8.size()));
        if (scalar.value <= 0xffff) {
            output.push_back(static_cast<char16_t>(scalar.value));
            continue;
        }
        const uint32_t offset = scalar.value - 0x10000;
        output.push_back(static_cast<char16_t>(0xd800 + (offset >> 10)));
        output.push_back(static_cast<char16_t>(0xdc00 + (offset & 0x3ff)));
    }
    return output;
}

std::vector<Win32TextSpanSegment> resolve_win32_text_spans(
    std::string_view utf8, std::span<const ui::TextSpanRun> spans, uint32_t default_color) {
    if (utf8.empty()) return {};
    std::vector<uint32_t> byte_to_u16(utf8.size() + 1, UINT32_MAX);
    uint32_t u16_len = 0;
    for (size_t i = 0; i < utf8.size();) {
        byte_to_u16[i] = u16_len;
        const auto lead = static_cast<uint8_t>(utf8[i]);
        size_t step = 1;
        uint32_t units = 1;
        if (lead < 0x80) {
            step = 1;
        } else if ((lead & 0xe0) == 0xc0 && i + 2 <= utf8.size()) {
            step = 2;
        } else if ((lead & 0xf0) == 0xe0 && i + 3 <= utf8.size()) {
            step = 3;
        } else if ((lead & 0xf8) == 0xf0 && i + 4 <= utf8.size()) {
            step = 4;
            units = 2;
        }
        i += step;
        u16_len += units;
    }
    byte_to_u16[utf8.size()] = u16_len;
    if (spans.empty()) {
        return {Win32TextSpanSegment{0, u16_len, default_color, 0, 0}};
    }

    std::vector<Win32TextSpanSegment> out;
    uint32_t cursor_u16 = 0;
    size_t last_byte = 0;
    for (const auto& span : spans) {
        if (span.byte_begin < last_byte || span.byte_begin >= span.byte_end ||
            span.byte_end > utf8.size()) {
            continue;
        }
        const uint32_t b16 = byte_to_u16[span.byte_begin];
        const uint32_t e16 = byte_to_u16[span.byte_end];
        if (b16 == UINT32_MAX || e16 == UINT32_MAX || e16 <= b16) continue;
        if (b16 > cursor_u16) {
            out.push_back({cursor_u16, b16, default_color, 0, 0});
        }
        out.push_back({
            b16,
            e16,
            span.color != 0 ? span.color : default_color,
            span.bg,
            span.flags,
        });
        cursor_u16 = e16;
        last_byte = span.byte_end;
    }
    if (cursor_u16 < u16_len) {
        out.push_back({cursor_u16, u16_len, default_color, 0, 0});
    }
    return out;
}

bool step_win32_spring(Win32Spring& spring, float seconds) noexcept {
    if (spring.settled(0)) return true;
    if (!(seconds > 0) || !std::isfinite(seconds)) return false;
    const float force = -spring.stiffness * (spring.value - spring.target) -
                        spring.damping * spring.velocity;
    spring.velocity += force * seconds;
    spring.value += spring.velocity * seconds;
    constexpr float epsilon = 1e-4f;
    if (std::abs(spring.value - spring.target) <= epsilon &&
        std::abs(spring.velocity) <= epsilon) {
        spring.value = spring.target;
        spring.velocity = 0;
        return true;
    }
    return false;
}

namespace {

using Affine = std::array<float, 6>;

Affine concatenate(const Affine& local, const Affine& parent) noexcept {
    const auto [a, b, c, d, x, y] = local;
    const auto [p, q, r, s, u, v] = parent;
    return {a*p + b*r, a*q + b*s, c*p + d*r, c*q + d*s, x*p + y*r + u, x*q + y*s + v};
}

Rect axis_aligned_bounds(const Affine& matrix, float w, float h) noexcept {
    const auto [a, b, c, d, x, y] = matrix;
    const float left = std::min({0.0f, a*w, c*h, a*w + c*h});
    const float top = std::min({0.0f, b*w, d*h, b*w + d*h});
    return {x + left, y + top, std::max({0.0f, a*w, c*h, a*w + c*h}) - left,
            std::max({0.0f, b*w, d*h, b*w + d*h}) - top};
}

Rect intersect(Rect a, Rect b) noexcept {
    const float left = std::max(a.x, b.x);
    const float top = std::max(a.y, b.y);
    return {left, top, std::max(0.0f, std::min(a.x + a.w, b.x + b.w) - left),
            std::max(0.0f, std::min(a.y + a.h, b.y + b.h) - top)};
}

bool scroll_surface(Win32Surface surface) noexcept {
    return surface == Win32Surface::Scroll || surface == Win32Surface::VirtualList;
}

template <typename Nodes>
std::vector<Win32Layer> plan_layers(Nodes&& nodes,
                                    std::span<const Win32SurfaceBinding> surfaces,
                                    float scale) {
    struct Geometry {
        Affine transform{1, 0, 0, 1, 0, 0};
        std::optional<Rect> clip;
        NodeId group = kNoNode;
        bool overlay = false;
    };
    std::vector<Win32Layer> layers(1);
    if (surfaces.empty()) {
        for (const auto& node : nodes) layers.back().paint_nodes.push_back(node.id);
        return layers;
    }

    const size_t node_count = std::ranges::size(nodes);
    std::vector<std::pair<NodeId, uint32_t>> node_slots;
    node_slots.reserve(node_count);
    uint32_t next_slot = 0;
    for (const auto& node : nodes) {
        node_slots.emplace_back(node.id, next_slot++);
    }
    std::sort(node_slots.begin(), node_slots.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    const auto find_slot = [&](NodeId id) -> std::optional<uint32_t> {
        const auto it = std::lower_bound(
            node_slots.begin(), node_slots.end(), id,
            [](const auto& entry, NodeId target) { return entry.first < target; });
        if (it == node_slots.end() || it->first != id) return std::nullopt;
        return it->second;
    };

    std::vector<std::pair<NodeId, Win32LayerKind>> external;
    external.reserve(surfaces.size());
    std::vector<uint8_t> external_subtrees(node_count, 0);
    for (const auto& surface : surfaces) {
        if (surface.kind == Win32LayerKind::GpuView || surface.kind == Win32LayerKind::WebView2) {
            external.emplace_back(surface.node_id, surface.kind);
            if (const auto slot = find_slot(surface.node_id)) external_subtrees[*slot] = 1;
        }
    }
    std::stable_sort(external.begin(), external.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    if (!external.empty()) {
        size_t out = 0;
        for (size_t i = 0; i < external.size(); ++i) {
            if (i + 1 < external.size() && external[i + 1].first == external[i].first) continue;
            external[out++] = external[i];
        }
        external.resize(out);
    }

    uint32_t rev_slot = static_cast<uint32_t>(node_count);
    for (const auto& node : nodes | std::views::reverse) {
        --rev_slot;
        if (node.parent != kNoNode && external_subtrees[rev_slot]) {
            if (const auto parent_slot = find_slot(node.parent)) external_subtrees[*parent_slot] = 1;
        }
    }
    std::vector<Geometry> child_geometry(node_count);
    std::vector<Win32Layer> overlays;
    uint32_t cur_slot = 0;
    for (const auto& node : nodes) {
        const uint32_t slot_idx = cur_slot++;
        Geometry geometry{};
        if (node.parent != kNoNode) {
            const auto parent_slot = find_slot(node.parent);
            if (!parent_slot) throw std::out_of_range("unknown Win32 layer parent");
            geometry = child_geometry[*parent_slot];
        }
        const auto& bounds = node.bounds;
        const auto& composite = node.composite;
        geometry.transform = concatenate(
            {composite.a, composite.b, composite.c, composite.d,
             (bounds.x + composite.tx) * scale, (bounds.y + composite.ty) * scale},
            geometry.transform);
        const float opacity = bounds.w > 0 && bounds.h > 0
            ? std::clamp(composite.opacity, 0.0f, 1.0f) : 0.0f;
        geometry.overlay |= node.surface == Win32Surface::Overlay;
        auto& order = geometry.overlay ? overlays : layers;
        // An effect on a common parent blends the already-composited subtree.
        // Pure Direct2D subtrees can keep their existing render-target layers.
        if (opacity < 1 && external_subtrees[slot_idx]) {
            auto& group = order.emplace_back();
            group.kind = Win32LayerKind::OpacityGroup;
            group.node_id = node.id;
            group.parent_group = geometry.group;
            group.opacity = opacity;
            geometry.group = node.id;
        }
        if (order.empty() || order.back().kind != Win32LayerKind::Direct2D ||
            order.back().parent_group != geometry.group) {
            order.emplace_back().parent_group = geometry.group;
        }
        auto& band = order.back();
        (geometry.overlay ? band.overlay_nodes : band.paint_nodes).push_back(node.id);
        const float width = bounds.w * scale;
        const float height = bounds.h * scale;

        const auto surface = std::lower_bound(
            external.begin(), external.end(), node.id,
            [](const auto& entry, NodeId target) { return entry.first < target; });
        if (surface != external.end() && surface->first == node.id) {
            auto& layer = order.emplace_back();
            layer.kind = surface->second;
            layer.node_id = node.id;
            layer.parent_group = geometry.group;
            layer.transform = geometry.transform;
            layer.scroll_clip = geometry.clip;
            layer.local_clip = {0, 0, width, height};
            layer.radius = std::clamp(node.paint.radius * scale, 0.0f,
                                      std::max(0.0f, std::min(width, height) / 2));
            layer.viewport = ui::GpuViewport::from_logical(bounds.w, bounds.h, scale);
        }

        if (scroll_surface(node.surface)) {
            const Rect clip = axis_aligned_bounds(geometry.transform, width, height);
            geometry.clip = geometry.clip ? intersect(*geometry.clip, clip) : clip;
            geometry.transform = concatenate(
                {1, 0, 0, 1, -composite.scroll_x * scale, -composite.scroll_y * scale},
                geometry.transform);
        }
        child_geometry[slot_idx] = geometry;
    }
    auto first_overlay = overlays.begin();
    if (first_overlay != overlays.end() && first_overlay->kind == Win32LayerKind::Direct2D &&
        layers.back().kind == Win32LayerKind::Direct2D &&
        first_overlay->parent_group == layers.back().parent_group) {
        layers.back().overlay_nodes = std::move(first_overlay->overlay_nodes);
        ++first_overlay;
    }
    layers.insert(layers.end(), std::make_move_iterator(first_overlay),
                  std::make_move_iterator(overlays.end()));
    return layers;
}

#ifdef _WIN32
using Microsoft::WRL::ComPtr;

class Win32TextContext final : public ITfContextOwner {
public:
    Win32TextContext(HWND window, float scale, std::shared_ptr<const ui::TextInputClient> surface)
        : client(std::move(surface)), scale(scale), window_(window) {}

    std::shared_ptr<const ui::TextInputClient> client;
    float scale;

    void detach() noexcept {
        window_ = nullptr;
        client.reset();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** result) noexcept override {
        if (!result) return E_POINTER;
        *result = nullptr;
        constexpr IID context_owner{0xaa80e80c, 0x2021, 0x11d2, {0x93, 0xe0, 0x00, 0x60, 0xb0, 0x67, 0xb8, 0x6e}};
        if (!IsEqualIID(iid, context_owner) && !IsEqualIID(iid, __uuidof(IUnknown))) return E_NOINTERFACE;
        *result = static_cast<ITfContextOwner*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++references_; }

    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const auto count = --references_;
        if (count == 0) delete this;
        return count;
    }

    HRESULT STDMETHODCALLTYPE GetACPFromPoint(const POINT* screen, DWORD, LONG* position) noexcept override {
        if (!screen || !position) return E_POINTER;
        *position = 0;
        if (!window_) return TF_E_NOLAYOUT;
        auto point = *screen;
        if (!ScreenToClient(window_, &point)) return TF_E_NOLAYOUT;
        try {
            const auto surface = client;
            const auto index = surface->character_index_at({point.x / scale, point.y / scale});
            if (!window_) return TF_E_NOLAYOUT;
            if (!index || *index > static_cast<uint32_t>(std::numeric_limits<LONG>::max())) return TF_E_INVALIDPOS;
            *position = static_cast<LONG>(*index);
            return S_OK;
        } catch (...) {
            return E_FAIL;
        }
    }

    HRESULT STDMETHODCALLTYPE GetTextExt(LONG start, LONG end, RECT* rect, BOOL* clipped) noexcept override {
        if (!rect || !clipped) return E_POINTER;
        *rect = {};
        *clipped = FALSE;
        if (start < 0 || end < start) return TF_E_INVALIDPOS;
        if (!window_) return TF_E_NOLAYOUT;
        try {
            const auto surface = client;
            const auto bounds = surface->bounds_for_range(
                {static_cast<uint32_t>(start), static_cast<uint32_t>(end)});
            const auto physical = bounds ? physical_rect(*bounds) : std::nullopt;
            if (!physical || !window_) return TF_E_NOLAYOUT;
            RECT viewport{};
            if (!GetClientRect(window_, &viewport)) return TF_E_NOLAYOUT;
            *clipped = physical->left < viewport.left || physical->top < viewport.top ||
                       physical->right > viewport.right || physical->bottom > viewport.bottom;
            if (physical->right < viewport.left || physical->left > viewport.right ||
                physical->bottom < viewport.top || physical->top > viewport.bottom) return S_OK;
            *rect = {std::max(physical->left, viewport.left), std::max(physical->top, viewport.top),
                     std::min(physical->right, viewport.right), std::min(physical->bottom, viewport.bottom)};
            return to_screen(*rect);
        } catch (...) {
            return E_FAIL;
        }
    }

    HRESULT STDMETHODCALLTYPE GetScreenExt(RECT* rect) noexcept override {
        if (!rect) return E_POINTER;
        *rect = {};
        if (!window_ || !GetClientRect(window_, rect)) return TF_E_NOLAYOUT;
        return to_screen(*rect);
    }

    HRESULT STDMETHODCALLTYPE GetStatus(TF_STATUS* status) noexcept override {
        if (!status) return E_POINTER;
        *status = {};
        return window_ ? S_OK : TF_E_DISCONNECTED;
    }

    HRESULT STDMETHODCALLTYPE GetWnd(HWND* window) noexcept override {
        if (!window) return E_POINTER;
        *window = window_;
        return window_ ? S_OK : TF_E_DISCONNECTED;
    }

    HRESULT STDMETHODCALLTYPE GetAttribute(REFGUID, VARIANT* value) noexcept override {
        if (!value) return E_POINTER;
        *value = {};
        return window_ ? S_OK : TF_E_DISCONNECTED;
    }

    std::optional<RECT> physical_rect(Rect bounds) const noexcept {
        if (!std::isfinite(bounds.x) || !std::isfinite(bounds.y) ||
            !std::isfinite(bounds.w) || !std::isfinite(bounds.h) || bounds.w < 0 || bounds.h < 0) return {};
        const auto pixel = [this](double logical) {
            const auto value = std::round(logical * scale);
            return static_cast<LONG>(std::clamp(value,
                double(std::numeric_limits<LONG>::min()), double(std::numeric_limits<LONG>::max())));
        };
        return RECT{pixel(bounds.x), pixel(bounds.y),
                    pixel(double(bounds.x) + bounds.w), pixel(double(bounds.y) + bounds.h)};
    }

private:
    HRESULT to_screen(RECT& rect) const noexcept {
        POINT first{rect.left, rect.top};
        POINT last{rect.right, rect.bottom};
        if (!ClientToScreen(window_, &first) || !ClientToScreen(window_, &last)) return TF_E_NOLAYOUT;
        rect = {first.x, first.y, last.x, last.y};
        return S_OK;
    }

    ULONG references_ = 1;
    HWND window_;
};

class ScopedImeContext {
    const HWND window_;

public:
    explicit ScopedImeContext(HWND window) : window_(window), value(ImmGetContext(window)) {}
    ~ScopedImeContext() { if (value) ImmReleaseContext(window_, value); }
    ScopedImeContext(const ScopedImeContext&) = delete;
    ScopedImeContext& operator=(const ScopedImeContext&) = delete;
    const HIMC value;
};

std::optional<std::u16string> composition_string(HIMC context, DWORD kind) {
    const LONG bytes = ImmGetCompositionStringW(context, kind, nullptr, 0);
    if (bytes < 0 || bytes % sizeof(char16_t) != 0) return {};
    std::u16string text(bytes / sizeof(char16_t), u'\0');
    if (bytes && ImmGetCompositionStringW(context, kind, text.data(), bytes) != bytes) return {};
    return text;
}

ui::Utf16Range composition_selection(HIMC context, uint32_t length) {
    const auto cursor = ImmGetCompositionStringW(context, GCS_CURSORPOS, nullptr, 0);
    const auto caret = cursor < 0 ? length : std::min(static_cast<uint32_t>(cursor), length);
    const auto bytes = ImmGetCompositionStringW(context, GCS_COMPATTR, nullptr, 0);
    if (bytes > 0 && static_cast<uint32_t>(bytes) == length) {
        std::vector<BYTE> attrs(length);
        if (ImmGetCompositionStringW(context, GCS_COMPATTR, attrs.data(), bytes) == bytes) {
            const auto target = [](BYTE attr) { return attr == ATTR_TARGET_CONVERTED || attr == ATTR_TARGET_NOTCONVERTED; };
            const auto first = std::find_if(attrs.begin(), attrs.end(), target);
            if (first != attrs.end()) {
                const auto last = std::find_if_not(first, attrs.end(), target);
                return {static_cast<uint32_t>(first - attrs.begin()), static_cast<uint32_t>(last - attrs.begin())};
            }
        }
    }
    return {caret, caret};
}

struct WinGpuSurface final : ui::GpuSurface {
    explicit WinGpuSurface(IDXGISwapChain1* chain) : chain(chain) {}
    ComPtr<IDXGISwapChain1> chain;
};

D2D_RECT_F dcomp_rect(Rect rect) noexcept {
    return {rect.x, rect.y, rect.x + rect.w, rect.y + rect.h};
}

struct NativeExternalVisual {
    ComPtr<IDCompositionVisual> parent;
    ComPtr<IDCompositionVisual> anchor;
    ComPtr<IDCompositionRectangleClip> clip;

    bool create(IDCompositionDevice& device) noexcept {
        return SUCCEEDED(device.CreateVisual(parent.GetAddressOf())) &&
               SUCCEEDED(device.CreateVisual(anchor.GetAddressOf())) &&
               SUCCEEDED(device.CreateRectangleClip(clip.GetAddressOf())) &&
               SUCCEEDED(parent->AddVisual(anchor.Get(), TRUE, nullptr)) &&
               SUCCEEDED(anchor->SetClip(clip.Get()));
    }

    bool place(const Win32Layer& layer) noexcept {
        const auto& [a, b, c, d, x, y] = layer.transform;
        const D2D_MATRIX_3X2_F matrix = D2D1::Matrix3x2F(a, b, c, d, x, y);
        const auto local = dcomp_rect(layer.local_clip);
        const float radius = layer.radius;
        const HRESULT parent_clip = layer.scroll_clip
            ? parent->SetClip(dcomp_rect(*layer.scroll_clip))
            : parent->SetClip(static_cast<IDCompositionClip*>(nullptr));
        return SUCCEEDED(parent_clip) &&
               SUCCEEDED(anchor->SetTransform(matrix)) &&
               SUCCEEDED(clip->SetLeft(local.left)) && SUCCEEDED(clip->SetTop(local.top)) &&
               SUCCEEDED(clip->SetRight(local.right)) && SUCCEEDED(clip->SetBottom(local.bottom)) &&
               SUCCEEDED(clip->SetTopLeftRadiusX(radius)) && SUCCEEDED(clip->SetTopLeftRadiusY(radius)) &&
               SUCCEEDED(clip->SetTopRightRadiusX(radius)) && SUCCEEDED(clip->SetTopRightRadiusY(radius)) &&
               SUCCEEDED(clip->SetBottomLeftRadiusX(radius)) && SUCCEEDED(clip->SetBottomLeftRadiusY(radius)) &&
               SUCCEEDED(clip->SetBottomRightRadiusX(radius)) && SUCCEEDED(clip->SetBottomRightRadiusY(radius));
    }
};

struct LayeredGraphics {
    struct Band {
        ComPtr<IDXGISwapChain1> chain;
        ComPtr<ID2D1Bitmap1> bitmap;
        ComPtr<IDCompositionVisual> visual;
    };

    struct OpacityGroup {
        ComPtr<IDCompositionVisual> visual;
        ComPtr<IDCompositionEffectGroup> effect;

        bool create(IDCompositionDevice& device) noexcept {
            return SUCCEEDED(device.CreateVisual(visual.GetAddressOf())) &&
                   SUCCEEDED(device.CreateEffectGroup(effect.GetAddressOf())) &&
                   SUCCEEDED(visual->SetEffect(effect.Get()));
        }
    };

    ComPtr<ID3D11Device> d3d;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID2D1DeviceContext> d2d;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> root;
    std::vector<Band> bands;
    std::unordered_map<NodeId, OpacityGroup> groups;
    D2D1_SIZE_U size{};

    bool initialize(HWND hwnd) noexcept {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                d3d.GetAddressOf(), nullptr, nullptr)) &&
            FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                d3d.ReleaseAndGetAddressOf(), nullptr, nullptr))) return false;

        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<ID2D1Factory1> d2d_factory;
        ComPtr<ID2D1Device> device;
        return SUCCEEDED(d3d.As(&dxgi)) &&
               SUCCEEDED(dxgi->GetAdapter(adapter.GetAddressOf())) &&
               SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(factory.GetAddressOf()))) &&
               SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_factory.GetAddressOf())) &&
               SUCCEEDED(d2d_factory->CreateDevice(dxgi.Get(), device.GetAddressOf())) &&
               SUCCEEDED(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, d2d.GetAddressOf())) &&
               SUCCEEDED(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(composition.GetAddressOf()))) &&
               SUCCEEDED(composition->CreateTargetForHwnd(hwnd, FALSE, target.GetAddressOf())) &&
               SUCCEEDED(composition->CreateVisual(root.GetAddressOf())) &&
               SUCCEEDED(target->SetRoot(root.Get()));
    }

    bool create_band(Band& band) noexcept {
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = size.width;
        desc.Height = size.height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

        const auto properties = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_PREMULTIPLIED));
        ComPtr<IDXGISurface> buffer;
        return SUCCEEDED(factory->CreateSwapChainForComposition(
                   d3d.Get(), &desc, nullptr, band.chain.GetAddressOf())) &&
               SUCCEEDED(band.chain->GetBuffer(0, IID_PPV_ARGS(buffer.GetAddressOf()))) &&
               SUCCEEDED(d2d->CreateBitmapFromDxgiSurface(buffer.Get(), properties, band.bitmap.GetAddressOf())) &&
               SUCCEEDED(composition->CreateVisual(band.visual.GetAddressOf())) &&
               SUCCEEDED(band.visual->SetContent(band.chain.Get()));
    }

    bool prepare_bands(D2D1_SIZE_U pixel_size, size_t count) {
        if (pixel_size.width != size.width || pixel_size.height != size.height) bands.clear();
        size = pixel_size;
        if (bands.size() > count) bands.resize(count);
        while (bands.size() < count) {
            Band band;
            if (!create_band(band)) return false;
            bands.push_back(std::move(band));
        }
        return true;
    }

    bool prepare_groups(std::span<const NodeId> group_ids) noexcept {
        for (const auto& entry : groups) {
            if (FAILED(entry.second.visual->RemoveAllVisuals())) return false;
        }
        std::erase_if(groups, [&](const auto& entry) {
            return !std::binary_search(group_ids.begin(), group_ids.end(), entry.first);
        });
        return true;
    }
};
#endif

} // namespace

std::vector<Win32Layer> plan_win32_layers(std::span<const Win32ContractNode> nodes,
                                        std::span<const Win32SurfaceBinding> surfaces,
                                        float scale) {
    return plan_layers(nodes, surfaces, scale);
}

#ifdef _WIN32
std::shared_ptr<const ui::GpuSurface> win32_gpu_surface(IDXGISwapChain1* chain) {
    return chain ? std::make_shared<WinGpuSurface>(chain) : nullptr;
}
#endif

struct Win32NativeHost::Impl {
    explicit Impl(Win32HostOptions value)
        : options(std::move(value)),
          dpi(options.dpi),
          backdrop(options.backdrop),
          configured_backdrop(options.backdrop) {
        require(dpi >= 48 && dpi <= 960, "invalid Win32 DPI");
    }

    ~Impl() {
#ifdef _WIN32
        close_native_window(false);
#endif
        clear_surfaces();
    }

    Win32HostOptions options;
    uint32_t dpi;
    WinBackdrop backdrop;
    WinBackdrop configured_backdrop;
    HostPagedNodeMap<Win32ContractNode> nodes;
    std::unordered_map<NodeId, Win32TextEditState> edit_states;
    struct TextUpdate {
        std::string text;
        ui::PreparedTextHandle prepared;
        uint32_t font_token;
        float font_size;
        float origin_x, origin_y;
        ui::FontVariantNumeric numeric;
    };
    std::unordered_map<NodeId, TextUpdate> pending_text;
    std::unique_ptr<Win32AgentBridge> agent;
    std::unordered_map<NodeId, ui::AgentHandle> agent_nodes;
    std::vector<NodeId> roots;
    std::shared_ptr<ui::VirtualAccessibilityScene> accessibility_scene;
    uint64_t accessibility_revision = 1;
    std::unordered_map<NodeId, uint32_t> visual_ids;
    std::vector<Win32CompositionVisual> visuals;
    std::vector<Win32Transition> transitions;
    Win32FrameStats frame;
    uint64_t frames = 0;
    uint64_t operations = 0;
    uint32_t next_visual_id = 1;
    std::unordered_map<NodeId, std::shared_ptr<const ui::TextInputClient>> text_inputs;

    struct ExternalSurface {
        std::shared_ptr<ui::GpuViewHost> gpu;
        Win32WebView2Binding webview;
#ifdef _WIN32
        std::unique_ptr<NativeExternalVisual> visual;
        ui::GpuViewport web_size;
        ComPtr<IDXGISwapChain1> presented;
        bool web_bound = false;

        bool bind_webview(IDCompositionVisual* anchor, ui::GpuViewport viewport) noexcept {
            try {
                return webview(anchor, viewport);
            } catch (...) {
                return false;
            }
        }

        void release_visual() noexcept {
            if (web_bound) bind_webview(nullptr, {});
            web_bound = false;
            presented.Reset();
            visual.reset();
        }
#endif
        ~ExternalSurface() {
#ifdef _WIN32
            release_visual();
#endif
            if (gpu) gpu->shutdown();
        }
    };
    using SurfaceMap = std::unordered_map<NodeId, std::shared_ptr<ExternalSurface>>;
    SurfaceMap surfaces;

    SurfaceMap& edit_surfaces() {
#ifdef _WIN32
        // Keep both the layer plan and its surface bindings stable across
        // callbacks from DirectComposition/WebView2 during paint.
        if (painting) {
            if (!pending_surfaces) pending_surfaces.emplace(surfaces);
            return *pending_surfaces;
        }
#endif
        return surfaces;
    }

    void replace_surface(NodeId id, std::shared_ptr<ExternalSurface> surface) {
        auto& bindings = edit_surfaces();
        if (surface) {
            // A departing binding can call back into the host on detach.
            const auto retired = std::exchange(bindings[id], std::move(surface));
        } else {
            const auto retired = bindings.extract(id);
        }
    }

    void clear_surfaces() {
        SurfaceMap retired;
        retired.swap(edit_surfaces());
    }

    std::vector<const Win32ContractNode*> preorder() const {
        std::vector<const Win32ContractNode*> order;
        order.reserve(nodes.size());
        const auto visit = [&](const auto& self, NodeId id) -> void {
            const auto& node = require_node(id);
            order.push_back(&node);
            for (const NodeId child : node.children) self(self, child);
        };
        for (const NodeId root : roots) visit(visit, root);
        return order;
    }

    using VirtualProjections = std::unordered_map<NodeId, std::vector<ui::ProjectedAccessNode>>;

    std::optional<VirtualProjections> project_virtual_accessibility() const {
        VirtualProjections projections;
        const auto scene = accessibility_scene;
        if (!scene) return projections;

        // Activity and provider callbacks can synchronously apply or reset the host.
        // Run them before borrowing any nodes or child lists for traversal.
        const auto revision = accessibility_revision;
        scene->set_active(true);
        if (revision != accessibility_revision) return std::nullopt;
        for (const auto surface : scene->surfaces()) {
            if (!nodes.contains(surface)) continue;
            auto fragments = scene->project(surface);
            if (revision != accessibility_revision) return std::nullopt;
            std::erase_if(fragments, [](const auto& fragment) { return fragment.descriptor.role == Role::None; });
            if (!fragments.empty()) projections.emplace(surface, std::move(fragments));
        }
        return projections;
    }

    std::vector<Win32Layer> composition_layers() const {
        auto order = preorder();
        std::vector<Win32SurfaceBinding> bindings;
        bindings.reserve(surfaces.size());
        for (const auto& [id, surface] : surfaces) {
            bindings.push_back({id, surface->gpu ? Win32LayerKind::GpuView : Win32LayerKind::WebView2});
        }
        return plan_layers(order | std::views::transform([](const auto* node) -> const auto& {
            return *node;
        }), bindings, scale());
    }

#ifdef _WIN32
    struct NativeEditor {
        HWND window;
        std::shared_ptr<ITfContext> context;
    };
    std::unordered_map<NodeId, NativeEditor> editors;
    NodeId text_focus = kNoNode;
    ComPtr<Win32TextContext> text_context;
    char16_t pending_surrogate = 0;
    DWORD candidate_mask = 1;
    bool ime_session = false;

    HWND hwnd = nullptr;
    std::shared_ptr<detail::UiaWindow> uia_window;
    bool uia_reading = false;
    uint64_t uia_revision = 0;
    NodeId uia_focus = kNoNode;
    HWND accessory_owner = nullptr;
    struct Confirmation {
        std::optional<ui::AgentDecision> pressed;
        std::optional<ui::AgentDecision> decision;
    };
    std::optional<Confirmation> confirmation;
    bool native_window_created = false;
    bool com_initialized = false;
    bool backdrop_applied = false;
    ID2D1Factory* d2d_factory = nullptr;
    ID2D1HwndRenderTarget* render_target = nullptr;
    std::unique_ptr<LayeredGraphics> layered;
    std::vector<Win32Layer> layers;
    std::vector<NodeId> band_nodes_scratch;
    std::vector<NodeId> band_overlays_scratch;
    std::vector<NodeId> group_ids_scratch;
    std::optional<SurfaceMap> pending_surfaces;
    enum class DeferredClose { None, WindowMessage, Host };
    DeferredClose deferred_close = DeferredClose::None;
    bool painting = false;
    bool composition_dirty = false;
    static constexpr UINT_PTR kGpuTimer = 1;
    bool gpu_timer = false;
    ui::HatchRegistry hatches;
    std::unordered_map<NodeId, ui::Hatch<ui::Win32View>> hatch_keys;

    void revoke_hatch(NodeId id) noexcept {
        const auto found = hatch_keys.find(id);
        if (found == hatch_keys.end()) return;
        hatches.revoke(found->second);
        hatch_keys.erase(found);
    }

    void clear_hatches() noexcept {
        hatches.clear();
        hatch_keys.clear();
    }
#endif

    Win32ContractNode& require_node(NodeId id) {
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw std::out_of_range("unknown Win32 host node");
        return found->second;
    }

    const Win32ContractNode& require_node(NodeId id) const {
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw std::out_of_range("unknown Win32 host node");
        return found->second;
    }

    [[nodiscard]] Win32TextEditState text_edit_state(NodeId id) const {
        const auto saved = edit_states.find(id);
        auto state = saved == edit_states.end() ? Win32TextEditState{} : saved->second;
#ifdef _WIN32
        const auto found = editors.find(id);
        if (found != editors.end()) {
            const HWND editor = found->second.window;
            state.focused = GetFocus() == editor;
            state.composing = state.composing || native_composing(found->second);
            DWORD start = 0, end = 0;
            SendMessageW(editor, EM_GETSEL, reinterpret_cast<WPARAM>(&start),
                         reinterpret_cast<LPARAM>(&end));
            state.selection_start = start;
            state.selection_end = end;
        }
#endif
        return state;
    }

    [[nodiscard]] bool human_editing(NodeId id) const {
        const auto state = text_edit_state(id);
        return state.focused || state.composing;
    }

    static void set_text(Win32ContractNode& node, TextUpdate update) {
        node.text_utf16 = utf8_to_utf16(update.text);
        node.text = std::move(update.text);
        node.font_token = update.font_token;
        node.font_size = update.font_size;
        node.text_origin_x = update.origin_x;
        node.text_origin_y = update.origin_y;
        node.font_variant_numeric = update.numeric;
        node.legacy_text_width = -1;
        node.prepared_text = std::move(update.prepared);
        node.legacy_text = !node.prepared_text ||
            node.prepared_text->format != ui::PreparedTextFormat::DirectWrite;
    }

    void reconcile_pending_text(NodeId id) {
        if (human_editing(id)) return;
        const auto pending = pending_text.find(id);
        if (pending == pending_text.end()) return;
        const auto found = nodes.find(id);
        if (found == nodes.end()) {
            pending_text.erase(pending);
            return;
        }
        auto& node = found->second;
        set_text(node, pending->second);
#ifdef _WIN32
        sync_legacy_text(node);
#endif
        pending_text.erase(pending);
#ifdef _WIN32
        const auto editor = editors.find(id);
        if (editor != editors.end()) {
            SetWindowTextW(editor->second.window,
                           reinterpret_cast<LPCWSTR>(node.text_utf16.c_str()));
        }
        if (hwnd != nullptr) InvalidateRect(hwnd, nullptr, FALSE);
#endif
    }

    bool unmount_agent_node(NodeId id) {
        const auto found = agent_nodes.find(id);
        if (found == agent_nodes.end()) return false;
        const bool retired = agent->unmount(found->second);
        agent_nodes.erase(found);
        return retired;
    }

    [[nodiscard]] std::string accessibility_tree_json() const;

    ui::AgentHost agent_callbacks(ui::AgentHost callbacks) {
        if (!callbacks.inspect_accessibility) {
            callbacks.inspect_accessibility = [this] { return accessibility_tree_json(); };
        }
#ifdef _WIN32
        if (!callbacks.allow) {
            if (!callbacks.monotonic_now) callbacks.monotonic_now = std::chrono::steady_clock::now;
            auto now = callbacks.monotonic_now;
            callbacks.allow = [this, now = std::move(now)](const ui::AgentInvocation& call,
                std::string_view prompt, ui::AgentHost::Time deadline, std::stop_token cancel) {
                return confirm_native(call, prompt, deadline, now, cancel);
            };
        }
#endif
        return callbacks;
    }

    void insert_child(NodeId parent, NodeId child, NodeId before) {
        std::vector<NodeId>* order = nullptr;
        if (parent == kNoNode) {
            require(before == kNoNode, "a root node cannot have a sibling anchor");
            order = &roots;
        } else {
            order = &require_node(parent).children;
        }
        const auto anchor = before == kNoNode
                                ? order->end()
                                : std::find(order->begin(), order->end(), before);
        require(before == kNoNode || anchor != order->end(), "unknown Win32 sibling anchor");
        if (anchor != order->end()) {
            const auto& anchor_node = require_node(*anchor);
            require(anchor_node.parent == parent, "Win32 sibling anchor has another parent");
        }
        order->insert(anchor, child);
    }

    std::vector<NodeId> erase_subtree(NodeId id) {
        std::vector<NodeId> removed;
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw std::out_of_range("unknown Win32 host node");
        std::function<void(NodeId)> collect = [&](NodeId current) {
            auto it = nodes.find(current);
            if (it == nodes.end()) return;
            const auto children = it->second.children;
            for (const auto child : children) collect(child);
            removed.push_back(current);
        };
        collect(id);

        const NodeId parent = found->second.parent;
        std::vector<NodeId>& order = parent == kNoNode ? roots : require_node(parent).children;
        const auto position = std::find(order.begin(), order.end(), id);
        if (position != order.end()) order.erase(position);
        for (const auto removed_id : removed) {
            unmount_agent_node(removed_id);
            edit_states.erase(removed_id);
            pending_text.erase(removed_id);
#ifdef _WIN32
            if (text_focus == removed_id) clear_text_focus(false);
            revoke_hatch(removed_id);
            editors.erase(removed_id);
#endif
            text_inputs.erase(removed_id);
            replace_surface(removed_id, nullptr);
            nodes.erase(removed_id);
        }
        std::erase_if(transitions, [&](const Win32Transition& transition) {
            return std::find(removed.begin(), removed.end(), transition.node_id) != removed.end();
        });
        return removed;
    }

    void reorder_child(NodeId parent, NodeId id, NodeId before) {
        auto& order = require_node(parent).children;
        const auto current = std::find(order.begin(), order.end(), id);
        require(current != order.end(), "moved node is not a child of its parent");
        require(before != id, "a node cannot precede itself");
        const auto anchor = before == kNoNode
                                ? order.end()
                                : std::find(order.begin(), order.end(), before);
        require(before == kNoNode || anchor != order.end(), "unknown Win32 sibling anchor");
        const bool same_position = (current + 1 == order.end() && before == kNoNode) ||
                                   (current + 1 != order.end() && current + 1 == anchor);
        if (same_position) return;
        const NodeId moved = *current;
        order.erase(current);
        const auto next_anchor = before == kNoNode
                                     ? order.end()
                                     : std::find(order.begin(), order.end(), before);
        order.insert(next_anchor, moved);
    }

    [[nodiscard]] float scale() const noexcept {
        return static_cast<float>(dpi) / static_cast<float>(kWin32BaseDpi);
    }

    [[nodiscard]] float physical_edge(float logical) const noexcept {
        return std::round(logical * scale());
    }

    [[nodiscard]] Rect physical_rect(Rect logical) const noexcept {
        const float left = physical_edge(logical.x);
        const float top = physical_edge(logical.y);
        const float right = physical_edge(logical.x + logical.w);
        const float bottom = physical_edge(logical.y + logical.h);
        return {left, top, std::max(0.0f, right - left), std::max(0.0f, bottom - top)};
    }

    void recompute_geometry() {
        std::function<void(NodeId, float, float)> visit = [&](NodeId id, float parent_x, float parent_y) {
            auto& node = require_node(id);
            node.world_bounds = {parent_x + node.bounds.x, parent_y + node.bounds.y,
                                 node.bounds.w, node.bounds.h};
            node.physical_bounds = physical_rect(node.world_bounds);
            const float next_x = node.world_bounds.x;
            const float next_y = node.world_bounds.y;
            for (const auto child : node.children) visit(child, next_x, next_y);
        };
        for (const auto root_id : roots) visit(root_id, 0, 0);
    }

    static std::span<const NodeId> ordered_children(const Win32ContractNode& node) noexcept {
        return node.paint_children.empty() ? std::span(node.children) : std::span(node.paint_children);
    }

    void rebuild_visuals(bool count_changes) {
        for (auto it = visual_ids.begin(); it != visual_ids.end();) {
            const auto node = nodes.find(it->first);
            if (node == nodes.end() || !node->second.repaint_layer) {
                if (count_changes) ++frame.visuals_removed;
                it = visual_ids.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& [id, node] : nodes) {
            (void)id;
            node.visual_id = 0;
        }

        std::vector<Win32CompositionVisual> next;
        const auto ensure_visual = [&](NodeId id) {
            auto found = visual_ids.find(id);
            if (found != visual_ids.end()) return found->second;
            const uint32_t visual = next_visual_id++;
            visual_ids.emplace(id, visual);
            if (count_changes) ++frame.visuals_added;
            return visual;
        };
        std::function<void(NodeId, uint32_t, float, float)> visit =
            [&](NodeId id, uint32_t parent_visual, float parent_visual_x, float parent_visual_y) {
                auto& node = require_node(id);
                uint32_t nearest_visual = parent_visual;
                float nearest_x = parent_visual_x;
                float nearest_y = parent_visual_y;
                if (node.repaint_layer) {
                    const uint32_t visual = ensure_visual(id);
                    node.visual_id = visual;
                    const Rect physical = node.physical_bounds;
                    const float parent_device_x = physical_edge(parent_visual_x);
                    const float parent_device_y = physical_edge(parent_visual_y);
                    next.push_back({visual, id, parent_visual,
                                    {physical.x - parent_device_x, physical.y - parent_device_y,
                                     physical.w, physical.h},
                                    physical, node.composite.opacity});
                    nearest_visual = visual;
                    nearest_x = node.world_bounds.x;
                    nearest_y = node.world_bounds.y;
                }
                const auto paint_order = [&](NodeId child) { return require_node(child).paint_order; };
                if (std::ranges::any_of(node.children, paint_order)) {
                    node.paint_children = node.children;
                    std::ranges::stable_sort(node.paint_children, {}, paint_order);
                } else {
                    node.paint_children.clear();
                }
                for (const auto child : ordered_children(node)) {
                    visit(child, nearest_visual, nearest_x, nearest_y);
                }
            };
        for (const auto root_id : roots) visit(root_id, 0, 0, 0);
        visuals = std::move(next);
    }

    [[nodiscard]] WinBackdrop requested_backdrop() const {
        std::function<const Win32ContractNode*(NodeId)> find =
            [&](NodeId id) -> const Win32ContractNode* {
                const auto found = nodes.find(id);
                if (found == nodes.end()) return nullptr;
                if (found->second.paint.backdrop != 0) return &found->second;
                for (const auto child : found->second.children) {
                    if (const auto* match = find(child)) return match;
                }
                return nullptr;
            };
        for (const auto root_id : roots) {
            if (const auto* match = find(root_id)) {
                return static_cast<WinBackdrop>(match->paint.backdrop);
            }
        }
        return configured_backdrop;
    }

    void finish_frame() {
        recompute_geometry();
        rebuild_visuals(true);
        const auto next_backdrop = requested_backdrop();
        frame.backdrop_changed = next_backdrop != backdrop;
        backdrop = next_backdrop;
        ++frames;
        operations += frame.operations;
        sync_native_frame();
    }

    void sync_native_frame() {
#ifdef _WIN32
        if (hwnd == nullptr) return;
        apply_backdrop();
        sync_composition();
        InvalidateRect(hwnd, nullptr, FALSE);
        refresh_text_geometry();
#endif
    }

#ifdef _WIN32
    [[nodiscard]] bool text_input_composing(NodeId id) const {
        const auto context = text_context;
        const auto client = context ? context->client : nullptr;
        return text_focus == id && GetFocus() == hwnd && client && client->composing();
    }

    std::shared_ptr<const ui::TextInputClient> clear_text_focus(bool cancel) {
        auto old = std::move(text_context);
        text_focus = kNoNode;
        pending_surrogate = 0;
        candidate_mask = 1;
        const bool composing = std::exchange(ime_session, false);
        if (!old) return {};
        const auto client = old->client;
        old->detach();
        if (composing && hwnd && GetFocus() == hwnd) {
            const ScopedImeContext input(hwnd);
            if (input.value) ImmNotifyIME(input.value, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
        }
        if (cancel) client->cancel_composition();
        return client;
    }

    void cancel_retained_composition(NodeId id, const std::shared_ptr<const ui::TextInputClient>& client) noexcept {
        const auto still_bound = [&] {
            const auto found = text_inputs.find(id);
            return found != text_inputs.end() && found->second == client;
        };
        try {
            if (client && still_bound() && client->composing() && still_bound()) {
                client->set_marked_text(std::nullopt, {}, {});
            }
        } catch (...) {
            // Text callbacks must not unwind through native teardown.
        }
    }

    void refresh_text_geometry() const noexcept {
        const auto owner = text_context;
        if (!owner || !hwnd || GetFocus() != hwnd) return;
        owner->scale = scale();
        const auto client = owner->client;
        try {
            const auto bounds = client->caret_bounds();
            if (!bounds || owner.Get() != text_context.Get()) return;
            const auto rect = owner->physical_rect(*bounds);
            if (!rect) return;
            const ScopedImeContext input(hwnd);
            if (!input.value) return;
            for (DWORD i = 0; i != 4; ++i) {
                if (!(candidate_mask & (1u << i))) continue;
                CANDIDATEFORM candidate{};
                candidate.dwIndex = i;
                candidate.dwStyle = CFS_CANDIDATEPOS;
                candidate.ptCurrentPos = {rect->left, rect->bottom};
                ImmSetCandidateWindow(input.value, &candidate);
            }
        } catch (...) {
            // Geometry providers are application callbacks. Never unwind
            // through window procedures or synchronous IME notifications.
        }
    }

    bool input_character(const ui::TextInputClient& client, uint32_t value, bool wide) {
        if (value == L'\r' || value == L'\b') {
            pending_surrogate = 0;
            if (value == L'\r') client.insert_newline();
            else client.delete_backward();
            return true;
        }
        if (value < 0x20 || value == 0x7f || value > 0x10ffff) {
            pending_surrogate = 0;
            return false;
        }
        if (value > 0xffff) {
            pending_surrogate = 0;
            value -= 0x10000;
            const char16_t pair[] = {static_cast<char16_t>(0xd800 + (value >> 10)),
                                     static_cast<char16_t>(0xdc00 + (value & 0x3ff))};
            client.replace_text(std::nullopt, {pair, 2});
        } else if (value >= 0xd800 && value <= 0xdbff) {
            pending_surrogate = wide ? 0 : static_cast<char16_t>(value);
        } else if (value >= 0xdc00 && value <= 0xdfff) {
            const char16_t pair[] = {std::exchange(pending_surrogate, 0), static_cast<char16_t>(value)};
            if (!wide && pair[0]) client.replace_text(std::nullopt, {pair, 2});
        } else {
            pending_surrogate = 0;
            const auto unit = static_cast<char16_t>(value);
            client.replace_text(std::nullopt, {&unit, 1});
        }
        return true;
    }

    std::optional<LRESULT> text_input_message(HWND window, UINT message, WPARAM key, LPARAM flags) {
        const auto owner = text_context;
        if (!owner) return {};
        const auto client = owner->client;
        if (message == WM_KILLFOCUS) {
            pending_surrogate = 0;
            ime_session = false;
            candidate_mask = 1;
            client->cancel_composition();
            return {};
        }
        if (message == WM_IME_SETCONTEXT) {
            return DefWindowProcW(window, message, key, flags & ~ISC_SHOWUICOMPOSITIONWINDOW);
        }
        if (GetFocus() != window) return {};
        switch (message) {
        case WM_SETFOCUS:
            refresh_text_geometry();
            return {};
        case WM_IME_STARTCOMPOSITION:
            ime_session = true;
            pending_surrogate = 0;
            refresh_text_geometry();
            return 0;
        case WM_IME_COMPOSITION: {
            const ScopedImeContext input(window);
            if (!input.value) return {};
            if (flags & GCS_RESULTSTR) {
                if (const auto text = composition_string(input.value, GCS_RESULTSTR)) {
                    client->replace_text(std::nullopt, *text);
                }
            }
            if (owner.Get() != text_context.Get() || GetFocus() != window) return 0;
            if (flags & (GCS_COMPSTR | GCS_COMPATTR | GCS_CURSORPOS | GCS_COMPCLAUSE)) {
                if (const auto text = composition_string(input.value, GCS_COMPSTR)) {
                    const auto selected = composition_selection(input.value, static_cast<uint32_t>(text->size()));
                    client->set_marked_text(std::nullopt, *text, selected);
                }
            } else if (flags == 0) {
                client->cancel_composition();
            }
            refresh_text_geometry();
            return 0;
        }
        case WM_IME_ENDCOMPOSITION:
            ime_session = false;
            candidate_mask = 1;
            client->cancel_composition();
            refresh_text_geometry();
            return 0;
        case WM_IME_NOTIFY:
            if (key == IMN_OPENCANDIDATE || key == IMN_CHANGECANDIDATE) {
                candidate_mask |= static_cast<DWORD>(flags) & 0xfu;
                refresh_text_geometry();
            } else if (key == IMN_CLOSECANDIDATE) {
                candidate_mask &= ~static_cast<DWORD>(flags);
            }
            return {};
        case WM_IME_CHAR:
        case WM_CHAR:
        case WM_UNICHAR:
            if (message == WM_UNICHAR && key == UNICODE_NOCHAR) return TRUE;
            if (key > 0x10ffff || !input_character(*client, static_cast<uint32_t>(key), message == WM_UNICHAR)) return {};
            break;
        case WM_KEYDOWN:
            if (key == VK_ESCAPE && client->composing()) {
                ime_session = false;
                const ScopedImeContext input(window);
                if (input.value) ImmNotifyIME(input.value, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
                if (owner.Get() == text_context.Get()) client->cancel_composition();
            } else if (key == VK_DELETE && !ime_session) {
                client->delete_forward();
            } else {
                return {};
            }
            break;
        default: return {};
        }
        refresh_text_geometry();
        return 0;
    }

    static bool native_composing(const NativeEditor& editor) noexcept {
        // IMM associates every window on a thread with one default input
        // context. Its composition string belongs to the focused editor, so do
        // not attribute that shared state to an unfocused editor.
        if (GetFocus() != editor.window) return false;
        if (editor.context) {
            ITfContextComposition* context = nullptr;
            if (SUCCEEDED(editor.context->QueryInterface(IID_PPV_ARGS(&context)))) {
                IEnumITfCompositionView* compositions = nullptr;
                const HRESULT result = context->EnumCompositions(&compositions);
                context->Release();
                if (SUCCEEDED(result)) {
                    ITfCompositionView* composition = nullptr;
                    ULONG fetched = 0;
                    const HRESULT next = compositions->Next(1, &composition, &fetched);
                    release_com(composition);
                    compositions->Release();
                    if (next == S_OK && fetched == 1) return true;
                }
            }
        }
        const HIMC context = ImmGetContext(editor.window);
        if (context == nullptr) return false;
        const bool active = ImmGetCompositionStringW(context, GCS_COMPSTR, nullptr, 0) > 0;
        ImmReleaseContext(editor.window, context);
        return active;
    }

    static constexpr wchar_t kWindowClassName[] = L"Kova.Win32NativeHost";
    static constexpr NodeId kApproveButton = 4;
    static constexpr NodeId kDenyButton = 5;
    static_assert(win32_window_policy(Win32WindowMode::Accessory).extended_style ==
                  (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW));
    static_assert(win32_window_policy(Win32WindowMode::Accessory).mouse_activate_result == MA_NOACTIVATE);
    static_assert(win32_window_policy(Win32WindowMode::Accessory).show_command(SW_SHOW) == SW_SHOWNOACTIVATE);

    NodeId native_input_focus(HWND window) const {
        if (window == hwnd) return text_focus;
        if (!window) return kNoNode;
        for (const auto& [id, editor] : editors) {
            if (window == editor.window || IsChild(editor.window, window)) return id;
        }
        return kNoNode;
    }

    static void dispatch_native_message(const MSG& message) {
        if (message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) {
            for (HWND window = message.hwnd; window; window = GetAncestor(window, GA_PARENT)) {
                const auto input = win_input(window);
                if (!input) continue;
                const auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
                if (self) {
                    const auto focus = self->native_input_focus(message.hwnd);
                    if (window == message.hwnd || focus != kNoNode)
                        return dispatch_with_input(message, input, focus);
                }
                break;
            }
        }
        dispatch_with_input(message, {}, kNoNode);
    }

    static LRESULT CALLBACK window_proc(HWND window, UINT message,
                                        WPARAM wparam, LPARAM lparam) {
        auto* self = reinterpret_cast<Impl*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
            self = static_cast<Impl*>(create->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA,
                              reinterpret_cast<LONG_PTR>(self));
            if (self != nullptr) {
                self->hwnd = window;
                self->native_window_created = true;
            }
            return TRUE;
        }
        if (message == WM_DESTROY || message == WM_NCDESTROY) {
            detail::WinTransferState::close(window);
            delete static_cast<WinInputBinding*>(RemovePropW(window, kRichInputProperty));
        }
        if (self != nullptr) {
            return self->handle_window_message(window, message, wparam, lparam);
        }
        return DefWindowProcW(window, message, wparam, lparam);
    }

    static bool register_window_class() noexcept {
        static std::once_flag once;
        static bool registered = false;
        std::call_once(once, [] {
            WNDCLASSEXW window_class{};
            window_class.cbSize = sizeof(window_class);
            window_class.style = CS_HREDRAW | CS_VREDRAW;
            window_class.lpfnWndProc = &Impl::window_proc;
            window_class.hInstance = GetModuleHandleW(nullptr);
            window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
            window_class.lpszClassName = kWindowClassName;
            const ATOM atom = RegisterClassExW(&window_class);
            registered = atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        });
        return registered;
    }

    bool publish_uia_tree(HWND window) {
        if (uia_reading) return false;
        const auto focus = native_input_focus(GetFocus());
        const auto scene = accessibility_scene;
        const auto revision = accessibility_revision;
        if (uia_revision == revision && focus == uia_focus && (!scene || scene->active())) return true;
        struct ReadGuard {
            bool& reading;
            ~ReadGuard() { reading = false; }
        } guard{uia_reading};
        uia_reading = true;
        const auto state = uia_window;
        if (!state || state->hwnd() != window) return false;
        auto projections = project_virtual_accessibility();
        if (!projections) return false;

        auto tree = std::make_shared<detail::UiaTree>();
        tree->focus = focus;
        RECT client{};
        GetClientRect(window, &client);
        tree->nodes.push_back({.bounds = {0, 0, float(client.right), float(client.bottom)}});
        const auto visit = [&](auto&& self, NodeId id, size_t parent) -> void {
            const auto& node = require_node(id);
            const size_t index = tree->nodes.size();
            tree->nodes[parent].children.push_back(index);
            tree->nodes.push_back({.surface = id, .role = node.role, .metadata = node.accessibility,
                .name = node.name.empty() ? node.text : node.name, .value = node.text,
                .bounds = node.physical_bounds, .parent = parent});
            for (const auto child : node.children) self(self, child, index);
            const auto virtual_children = projections->find(id);
            if (virtual_children == projections->end()) return;
            for (auto& fragment : virtual_children->second) {
                auto& descriptor = fragment.descriptor;
                tree->nodes[index].children.push_back(tree->nodes.size());
                tree->nodes.push_back({.surface = id, .key = std::move(descriptor.stable_key),
                    .role = descriptor.role, .metadata = std::move(descriptor.metadata),
                    .name = std::move(descriptor.label), .value = std::move(descriptor.value),
                    .bounds = physical_rect(fragment.bounds), .parent = index});
            }
        };
        for (const auto root : roots) visit(visit, root, 0);
        state->publish(std::move(tree));
        uia_focus = focus;
        uia_revision = revision;
        return true;
    }

    void disconnect_uia() {
        if (auto provider = std::exchange(uia_window, nullptr)) provider->disconnect();
        ++accessibility_revision;
    }

    LRESULT handle_window_message(HWND window, UINT message,
                                  WPARAM wparam, LPARAM lparam) {
        if (message == detail::UiaWindow::query_message ||
            (message == WM_GETOBJECT && detail::is_uia_root_request(lparam))) {
            try {
                if (message == detail::UiaWindow::query_message) {
                    if (wparam != reinterpret_cast<WPARAM>(uia_window.get()) || !uia_window) return 0;
                    return publish_uia_tree(window);
                }
                if (!uia_window) uia_window = std::make_shared<detail::UiaWindow>(window);
                if (publish_uia_tree(window)) return detail::uia_window_provider(uia_window, wparam, lparam);
            } catch (...) {
                return 0;
            }
        }
        try {
            if (!confirmation) {
                const auto input = win_input(window);
                std::optional<LRESULT> result;
                if (input) {
                    const bool translated = translated_key && translated_key->hwnd == window &&
                        translated_key->message == message && translated_key->wParam == wparam &&
                        translated_key->lParam == lparam;
                    result = input->event(window, message, wparam, lparam, dpi / 96.0f, translated,
                                          native_input_focus(GetFocus()));
                }
                if (handle_transfer_input(window, message, wparam, lparam, dpi / 96.0f, input)) return 0;
                if (input && message == WM_MOUSEMOVE) refresh_input_cursor(window);
                if (result) return *result;
            }
            if (auto result = text_input_message(window, message, wparam, lparam)) return *result;
        } catch (...) {
            return DefWindowProcW(window, message, wparam, lparam);
        }
        switch (message) {
        case WM_MOUSEACTIVATE:
            if (const int result = win32_window_policy(options.window_mode).mouse_activate_result) return result;
            return DefWindowProcW(window, message, wparam, lparam);
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
            if (confirmation) {
                confirmation_click(message, lparam);
                return 0;
            }
            return DefWindowProcW(window, message, wparam, lparam);
        case WM_CANCELMODE:
            if (confirmation) confirmation->pressed.reset();
            return DefWindowProcW(window, message, wparam, lparam);
        case WM_PAINT: {
            if (painting) return 0;
            painting = true;
            PAINTSTRUCT paint{};
            BeginPaint(window, &paint);
            paint_frame();
            EndPaint(window, &paint);
            // Publish changes before retiring the old bindings. Detach
            // callbacks can stage more changes, so drain those as well.
            while (pending_surfaces) {
                SurfaceMap next = std::move(*pending_surfaces);
                pending_surfaces.reset();
                surfaces.swap(next);
            }
            painting = false;
            const auto close = std::exchange(deferred_close, DeferredClose::None);
            if (close == DeferredClose::Host) close_native_window();
            else if (hwnd && close == DeferredClose::WindowMessage) SendMessageW(hwnd, WM_CLOSE, 0, 0);
            if (!hwnd) {
                layers.clear();
                release_graphics();
            }
            if (std::exchange(composition_dirty, false) && hwnd) {
                sync_composition();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_PRINTCLIENT:
            paint_client(reinterpret_cast<HDC>(wparam));
            return 0;
        case WM_TIMER:
            if (wparam == kGpuTimer) {
                if (layered && present_gpu_frames()) (void)layered->composition->Commit();
                return 0;
            }
            return DefWindowProcW(window, message, wparam, lparam);
        case WM_SIZE:
            ++accessibility_revision;
            release_render_target();
            InvalidateRect(window, nullptr, FALSE);
            refresh_text_geometry();
            return 0;
        case WM_DPICHANGED: {
            const auto next_dpi = static_cast<uint32_t>(LOWORD(wparam));
            const auto* suggested = reinterpret_cast<const RECT*>(lparam);
            if (next_dpi >= 48 && next_dpi <= 960) {
                dpi = next_dpi;
                ++accessibility_revision;
                release_render_target();
                recompute_geometry();
                rebuild_visuals(false);
                if (suggested != nullptr) {
                    SetWindowPos(window, nullptr, suggested->left, suggested->top,
                                 suggested->right - suggested->left,
                                 suggested->bottom - suggested->top,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
                apply_backdrop();
                sync_composition();
                InvalidateRect(window, nullptr, FALSE);
                refresh_text_geometry();
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_CLOSE:
            if (painting) {
                if (deferred_close == DeferredClose::None) deferred_close = DeferredClose::WindowMessage;
                return 0;
            }
            clear_hatches();
            clear_surfaces();
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            if (options.window_mode == Win32WindowMode::Interactive) PostQuitMessage(0);
            return 0;
        case WM_NCDESTROY: {
            disconnect_uia();
            const LRESULT result = DefWindowProcW(window, message, wparam, lparam);
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            if (hwnd == window) hwnd = nullptr;
            native_window_created = false;
            const auto focused = text_focus;
            const auto client = clear_text_focus(false);
            clear_hatches();
            clear_surfaces();
            gpu_timer = false;
            editors.clear();
            if (!painting) {
                layers.clear();
                release_graphics();
            }
            cancel_retained_composition(focused, client);
            return result;
        }
        default:
            return DefWindowProcW(window, message, wparam, lparam);
        }
    }

    bool create_native_window() {
        if (hwnd != nullptr) return true;
        enable_per_monitor_dpi_awareness();
        if (!register_window_class()) return false;

        if (!com_initialized) {
            const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (SUCCEEDED(com_result)) {
                com_initialized = true;
            } else if (com_result != RPC_E_CHANGED_MODE) {
                return false;
            }
        }

        const std::u16string title = utf8_to_utf16(options.title);
        const DWORD style = options.window_mode == Win32WindowMode::Accessory
            ? WS_POPUP | WS_BORDER : WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
        const DWORD ex_style = win32_window_policy(options.window_mode).extended_style;
        RECT window_rect{0, 0, static_cast<LONG>(std::max(1u, options.width)),
                         static_cast<LONG>(std::max(1u, options.height))};
        (void)AdjustWindowRectEx(&window_rect, style, FALSE, ex_style);
        const HWND created = CreateWindowExW(
            ex_style, kWindowClassName, reinterpret_cast<LPCWSTR>(title.c_str()), style,
            CW_USEDEFAULT, CW_USEDEFAULT,
            window_rect.right - window_rect.left,
            window_rect.bottom - window_rect.top,
            accessory_owner, nullptr, GetModuleHandleW(nullptr), this);
        if (created == nullptr) return false;
        hwnd = created;
        native_window_created = true;
        dpi = window_dpi(hwnd);
        recompute_geometry();
        rebuild_visuals(false);
        initialize_graphics();
        apply_backdrop();
        sync_composition();
        return true;
    }

    void confirmation_click(UINT message, LPARAM position) noexcept {
        INPUT_MESSAGE_SOURCE source{};
        if (!GetCurrentInputMessageSource(&source) || source.originId != IMO_HARDWARE ||
            source.deviceType == IMDT_UNAVAILABLE) {
            confirmation->pressed.reset();
            return;
        }
        const float x = static_cast<float>(GET_X_LPARAM(position));
        const float y = static_cast<float>(GET_Y_LPARAM(position));
        const auto hits = [&](NodeId id) {
            const auto& rect = nodes.at(id).physical_bounds;
            return x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h;
        };
        std::optional<ui::AgentDecision> choice;
        if (hits(kApproveButton)) choice = ui::AgentDecision::Allow;
        if (hits(kDenyButton)) choice = ui::AgentDecision::Deny;
        if (message == WM_LBUTTONDOWN) {
            confirmation->pressed = choice;
        } else if (choice && std::exchange(confirmation->pressed, std::nullopt) == choice) {
            confirmation->decision = choice;
        } else {
            confirmation->pressed.reset();
        }
    }

    ui::AgentDecision confirm_native(const ui::AgentInvocation& call, std::string_view prompt,
                                    ui::AgentHost::Time deadline,
                                    const std::function<ui::AgentHost::Time()>& now,
                                    std::stop_token cancel) {
        using enum ui::AgentDecision;
        const HWND owner = hwnd;
        if (cancel.stop_requested()) return Cancel;
        if (owner == nullptr || GetWindowThreadProcessId(owner, nullptr) != GetCurrentThreadId() ||
            now() >= deadline) return Deny;

        const std::string description = prompt.empty()
            ? (call.reveal ? "Allow the agent to reveal a section?"
                           : "Allow the agent to run " + std::string(call.action) + "?")
            : std::string(prompt);
        constexpr uint32_t width = 420;
        constexpr uint32_t height = 208;
        Win32NativeHost banner({.title = "Kova agent confirmation",
                                .width = width, .height = height, .dpi = dpi,
                                .window_mode = Win32WindowMode::Accessory});
        banner.impl_->accessory_owner = owner;
        banner.impl_->confirmation.emplace();
        ui::FrameArena frame(2048 + description.size());
        const auto add = [&](NodeId id, NodeId parent, Role role, Rect bounds, uint32_t background,
                             std::string_view label, float font_size) {
            const auto text = frame.copy_string(label);
            KovaMountOp op{.opcode = KOVA_MOUNT_CREATE_NODE, .node_id = id};
            op.payload.create = {{parent, kNoNode}, id, static_cast<uint8_t>(label.empty()
                ? PrimitiveKind::View : PrimitiveKind::Text), static_cast<uint8_t>(role),
                static_cast<uint8_t>(label.empty() ? BOUNDARY_REPAINT_LAYER : 0), 0, text};
            frame.push(op);
            op.opcode = KOVA_MOUNT_SET_BOUNDS;
            op.payload.bounds = {bounds, 0};
            frame.push(op);
            op.opcode = KOVA_MOUNT_SET_PAINT;
            op.payload.paint = {background, 0xffffffff, 0, 0, 0, 4};
            frame.push(op);
            if (!label.empty()) {
                op.opcode = KOVA_MOUNT_SET_TEXT;
                op.payload.text = {text, 0, font_size};
                frame.push(op);
            }
        };
        add(1, kNoNode, Role::Dialog, {0, 0, width, height}, 0x1c222aff, "", 16);
        add(2, 1, Role::Heading, {20, 16, 380, 34}, 0, "Kova agent confirmation", 20);
        add(3, 1, Role::Text, {20, 55, 380, 85}, 0, description, 16);
        add(kDenyButton, 1, Role::Button, {220, 164, 72, 30}, 0x455064ff, "Deny", 16);
        add(kApproveButton, 1, Role::Button, {308, 164, 92, 30}, 0x155dbeff, "Approve", 16);
        banner.apply(frame.seal());
        if (!banner.create_window() || banner.impl_->d2d_factory == nullptr) return Deny;

        RECT owner_rect{};
        MONITORINFO monitor{.cbSize = sizeof(MONITORINFO)};
        if (!GetWindowRect(owner, &owner_rect) ||
            !GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor)) return Deny;
        const auto window = banner.impl_->hwnd;
        const int pixels_w = static_cast<int>(banner.logical_to_physical(width)) + 2;
        const int pixels_h = static_cast<int>(banner.logical_to_physical(height)) + 2;
        const auto& area = monitor.rcWork;
        const LONG x = std::max(area.left, std::min(owner_rect.right - pixels_w, area.right - pixels_w));
        const LONG y = std::max(area.top, std::min(owner_rect.top + 32, area.bottom - pixels_h));
        if (!SetWindowPos(window, HWND_TOPMOST, x, y, pixels_w, pixels_h,
                          SWP_NOACTIVATE | SWP_NOOWNERZORDER)) return Deny;
        if (!banner.impl_->ensure_render_target()) return Deny;

        const std::unique_ptr<void, decltype(&CloseHandle)> wake(
            CreateEventW(nullptr, TRUE, FALSE, nullptr), CloseHandle);
        if (!wake || !banner.show_window(SW_SHOWNOACTIVATE)) return Deny;
        const std::stop_callback signal(cancel, [&] { SetEvent(wake.get()); });
        while (!cancel.stop_requested() && banner.window_created()) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - now());
            if (remaining.count() <= 0) break;
            if (banner.impl_->confirmation->decision) return *banner.impl_->confirmation->decision;

            const HANDLE event = wake.get();
            const auto wait = MsgWaitForMultipleObjectsEx(1, &event,
                static_cast<DWORD>(std::min<int64_t>(remaining.count(), 300000)),
                QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (wait != WAIT_OBJECT_0 + 1) break;
            MSG message{};
            if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) continue;
            if (message.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(message.wParam));
                return Cancel;
            }
            dispatch_native_message(message);
        }
        return cancel.stop_requested() ? Cancel : Deny;
    }

    void close_native_window(bool retain_bindings = true) noexcept {
        if (painting) {
            deferred_close = DeferredClose::Host;
            return;
        }
        const auto focused = text_focus;
        const auto client = clear_text_focus(false);
        const HWND window = hwnd;
        disconnect_uia();
        hwnd = nullptr;
        native_window_created = false;
        clear_hatches();
        clear_surfaces();
        layers.clear();
        gpu_timer = false;
        editors.clear();
        if (window != nullptr) {
            detail::WinTransferState::close(window);
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            DestroyWindow(window);
        }
        release_graphics();
        if (com_initialized) {
            CoUninitialize();
            com_initialized = false;
        }
        if (retain_bindings) cancel_retained_composition(focused, client);
    }

    void initialize_graphics() noexcept {
        if (d2d_factory == nullptr) {
            (void)D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d_factory);
        }
    }

    void release_render_target() noexcept {
        release_com(render_target);
    }

    void release_layered() noexcept {
        if (!layered) return;
        for (auto& [id, surface] : surfaces) {
            (void)id;
            surface->release_visual();
            if (surface->gpu) surface->gpu->request_frame();
        }
        (void)layered->target->SetRoot(nullptr);
        (void)layered->composition->Commit();
        layered.reset();
    }

    void release_graphics() noexcept {
        release_render_target();
        release_layered();
        release_com(d2d_factory);
        backdrop_applied = false;
    }

    void apply_backdrop() noexcept {
        if (hwnd == nullptr) return;
        const BOOL dark = options.dark_mode ? TRUE : FALSE;
        (void)DwmSetWindowAttribute(
            hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        const int material = dwm_system_backdrop_type(backdrop);
        const HRESULT result = DwmSetWindowAttribute(
            hwnd, DWMWA_SYSTEMBACKDROP_TYPE, &material, sizeof(material));
        MARGINS margins{};
        if (backdrop == WinBackdrop::Mica || backdrop == WinBackdrop::Acrylic ||
            backdrop == WinBackdrop::MicaAlt) {
            margins = {-1, -1, -1, -1};
        }
        (void)DwmExtendFrameIntoClientArea(hwnd, &margins);
        backdrop_applied = SUCCEEDED(result);
    }

    void sync_composition() {
        if (!hwnd) return;
        if (painting) {
            composition_dirty = true;
            return;
        }
        if (surfaces.empty()) {
            layers.clear();
            release_layered();
        } else {
            layers = composition_layers();
            for (const auto& layer : layers) {
                if (layer.kind == Win32LayerKind::GpuView) surfaces.at(layer.node_id)->gpu->resize(layer.viewport);
            }
        }
        const bool has_gpu = std::ranges::any_of(surfaces, [](const auto& entry) {
            return entry.second->gpu != nullptr;
        });
        if (has_gpu && !gpu_timer) gpu_timer = SetTimer(hwnd, kGpuTimer, 8, nullptr) != 0;
        else if (!has_gpu && gpu_timer) {
            KillTimer(hwnd, kGpuTimer);
            gpu_timer = false;
        }
    }

    bool present_gpu_frames() noexcept {
        bool changed = false;
        for (auto& [id, surface] : surfaces) {
            (void)id;
            if (!surface->gpu || !surface->visual) continue;
            const auto frame = surface->gpu->take_frame();
            if (!frame) continue;
            const auto* native = dynamic_cast<const WinGpuSurface*>(frame->surface.get());
            if (!native || native->chain.Get() == surface->presented.Get()) continue;
            if (SUCCEEDED(surface->visual->anchor->SetContent(native->chain.Get()))) {
                surface->presented = native->chain;
                changed = true;
            }
        }
        return changed;
    }

    bool prepare_external(const Win32Layer& layer, ExternalSurface& surface) {
        if (!surface.visual) {
            auto visual = std::make_unique<NativeExternalVisual>();
            if (!visual->create(*layered->composition.Get())) return false;
            surface.visual = std::move(visual);
        }
        if (!surface.visual->place(layer)) return false;
        if (surface.webview && (!surface.web_bound || surface.web_size != layer.viewport)) {
            surface.web_bound = surface.bind_webview(surface.visual->anchor.Get(), layer.viewport);
            surface.web_size = layer.viewport;
            if (!surface.web_bound) surface.bind_webview(nullptr, {});
        }
        return true;
    }

    static D2D1_COLOR_F d2d_color(uint32_t bits) noexcept {
        const auto rgba = ui::rgba8_from_rrggbbaa(bits);
        constexpr float byte = 1.0f / 255.0f;
        return {rgba.r * byte, rgba.g * byte, rgba.b * byte, rgba.a * byte};
    }

    bool ensure_render_target() noexcept {
        if (hwnd == nullptr || d2d_factory == nullptr) return false;
        RECT client{};
        if (!GetClientRect(hwnd, &client)) return false;
        const D2D1_SIZE_U pixel_size{
            static_cast<UINT32>(std::max<LONG>(1, client.right - client.left)),
            static_cast<UINT32>(std::max<LONG>(1, client.bottom - client.top))};
        if (render_target != nullptr) {
            const auto current = render_target->GetPixelSize();
            if (current.width != pixel_size.width || current.height != pixel_size.height) {
                if (FAILED(render_target->Resize(pixel_size))) {
                    release_render_target();
                    return false;
                }
            }
            return true;
        }

        D2D1_RENDER_TARGET_PROPERTIES properties{};
        properties.dpiX = static_cast<float>(dpi);
        properties.dpiY = static_cast<float>(dpi);
        D2D1_HWND_RENDER_TARGET_PROPERTIES window_properties{};
        window_properties.hwnd = hwnd;
        window_properties.pixelSize = pixel_size;
        window_properties.presentOptions = D2D1_PRESENT_OPTIONS_NONE;
        if (FAILED(d2d_factory->CreateHwndRenderTarget(
                properties, window_properties, &render_target))) {
            render_target = nullptr;
            return false;
        }
        (void)render_target->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
        return true;
    }

    static void sync_legacy_text(Win32ContractNode& node) {
        if (!node.legacy_text || node.text.empty() ||
            (node.surface != Win32Surface::Text && node.surface != Win32Surface::Input)) return;
        const float width = std::max(0.0f, node.bounds.w - node.text_origin_x - node.border_width);
        if (width == node.legacy_text_width) return;
        node.prepared_text = ui::prepare_native_text(node.text, node.font_token, node.font_size,
                                                     width, node.font_variant_numeric);
        node.legacy_text_width = width;
    }

    void draw_text(ID2D1RenderTarget& target, ID2D1SolidColorBrush& brush,
                   const Win32ContractNode& node) noexcept {
        const auto& prepared = node.prepared_text;
        if (!prepared || prepared->format != ui::PreparedTextFormat::DirectWrite ||
            !prepared->platform_runs) return;
        const auto& runs = *static_cast<const ui::DirectWriteRuns*>(prepared->platform_runs.get());
        const uint32_t color = node.paint.color == 0 ? 0xf5f5f5ff : node.paint.color;
        target.PushAxisAlignedClip({0, 0, node.bounds.w, node.bounds.h}, D2D1_ANTIALIAS_MODE_ALIASED);
        if (!node.text_spans.empty() && !runs.empty()) {
            const auto segments = resolve_win32_text_spans(node.text, node.text_spans, color);
            const uint32_t total_u16 = segments.empty() ? 0 : segments.back().utf16_end;
            float min_x = runs.front().x, max_x = runs.front().x;
            float baseline_y = node.text_origin_y + runs.front().y;
            float font_sz = runs.front().size > 0 ? runs.front().size : node.font_size;
            for (const auto& run : runs) {
                min_x = std::min(min_x, run.x);
                float adv = 0;
                for (float a : run.advances) adv += a;
                max_x = std::max(max_x, run.x + adv);
            }
            const float total_w = std::max(0.0f, max_x - min_x);
            if (total_u16 > 0 && total_w > 0) {
                for (const auto& seg : segments) {
                    const float x0 = node.text_origin_x + min_x +
                        total_w * (static_cast<float>(seg.utf16_begin) / static_cast<float>(total_u16));
                    const float x1 = node.text_origin_x + min_x +
                        total_w * (static_cast<float>(seg.utf16_end) / static_cast<float>(total_u16));
                    if (ui::rgba8_from_rrggbbaa(seg.bg).a != 0) {
                        brush.SetColor(d2d_color(seg.bg));
                        target.FillRectangle({x0, baseline_y - font_sz * 0.85f, x1, baseline_y + font_sz * 0.25f},
                                             &brush);
                    }
                    target.PushAxisAlignedClip({x0, 0, x1, node.bounds.h}, D2D1_ANTIALIAS_MODE_ALIASED);
                    brush.SetColor(d2d_color(seg.color));
                    for (const auto& run : runs) {
                        const DWRITE_GLYPH_RUN glyphs{
                            run.face.get(), run.size, static_cast<UINT32>(run.indices.size()),
                            run.indices.data(), run.advances.empty() ? nullptr : run.advances.data(),
                            run.offsets.empty() ? nullptr : run.offsets.data(), run.sideways, run.bidi_level,
                        };
                        target.DrawGlyphRun({node.text_origin_x + run.x, node.text_origin_y + run.y},
                                            &glyphs, &brush, run.measuring_mode);
                    }
                    if ((seg.flags & 1u) != 0) {
                        target.FillRectangle({x0, baseline_y + 1.5f, x1, baseline_y + 2.5f}, &brush);
                    }
                    target.PopAxisAlignedClip();
                }
                target.PopAxisAlignedClip();
                return;
            }
        }
        brush.SetColor(d2d_color(color));
        for (const auto& run : runs) {
            const DWRITE_GLYPH_RUN glyphs{
                run.face.get(), run.size, static_cast<UINT32>(run.indices.size()),
                run.indices.data(), run.advances.empty() ? nullptr : run.advances.data(),
                run.offsets.empty() ? nullptr : run.offsets.data(), run.sideways, run.bidi_level,
            };
            target.DrawGlyphRun({node.text_origin_x + run.x, node.text_origin_y + run.y},
                                &glyphs, &brush, run.measuring_mode);
        }
        target.PopAxisAlignedClip();
    }

    void draw_node(ID2D1RenderTarget& target, ID2D1SolidColorBrush& brush,
                   const Win32ContractNode& node,
                   const D2D1::Matrix3x2F& parent_transform,
                   const std::vector<NodeId>* paint_nodes,
                   const std::vector<NodeId>* composition_groups) noexcept {
        const auto& bounds = node.bounds;
        const auto& composite = node.composite;
        const float opacity = std::clamp(composite.opacity, 0.0f, 1.0f);
        if (bounds.w <= 0 || bounds.h <= 0 || opacity == 0) return;

        const D2D1::Matrix3x2F local_transform(
            composite.a, composite.b, composite.c, composite.d,
            bounds.x + composite.tx, bounds.y + composite.ty);
        const auto transform = local_transform * parent_transform;
        target.SetTransform(transform);

        // Composite the whole subtree together so overlapping children blend
        // before group opacity is applied.
        ID2D1Layer* layer = nullptr;
        if (opacity < 1 && (!composition_groups ||
            !std::binary_search(composition_groups->begin(), composition_groups->end(), node.id))) {
            if (FAILED(target.CreateLayer(nullptr, &layer))) return;
            auto params = D2D1::LayerParameters();
            params.opacity = opacity;
            target.PushLayer(params, layer);
        }

        const D2D1_RECT_F rect{0, 0, bounds.w, bounds.h};
        if (!paint_nodes || std::binary_search(paint_nodes->begin(), paint_nodes->end(), node.id)) {
            const float maximum_radius = std::min(bounds.w, bounds.h) / 2;
            const float radius = std::clamp(node.paint.radius, 0.0f, maximum_radius);
            if (ui::rgba8_from_rrggbbaa(node.paint.bg).a != 0) {
                brush.SetColor(d2d_color(node.paint.bg));
                if (radius > 0) {
                    const D2D1_ROUNDED_RECT rounded{rect, radius, radius};
                    target.FillRoundedRectangle(rounded, &brush);
                } else {
                    target.FillRectangle(rect, &brush);
                }
            }
            if (node.border_width > 0 && ui::rgba8_from_rrggbbaa(node.paint.border_color).a != 0) {
                brush.SetColor(d2d_color(node.paint.border_color));
                if (radius > 0) {
                    const D2D1_ROUNDED_RECT rounded{rect, radius, radius};
                    target.DrawRoundedRectangle(rounded, &brush, node.border_width);
                } else {
                    target.DrawRectangle(rect, &brush, node.border_width);
                }
            }
            if (node.surface == Win32Surface::Text ||
                (node.surface == Win32Surface::Input && !editors.contains(node.id))) {
                draw_text(target, brush, node);
            }
        }
        const bool scrolls = scroll_surface(node.surface);
        auto child_transform = transform;
        if (scrolls) {
            target.PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);
            child_transform = D2D1::Matrix3x2F::Translation(-composite.scroll_x, -composite.scroll_y) *
                              transform;
        }
        for (const auto child : ordered_children(node)) {
            const auto found = nodes.find(child);
            if (found != nodes.end()) {
                draw_node(target, brush, found->second, child_transform, paint_nodes, composition_groups);
            }
        }
        if (scrolls) target.PopAxisAlignedClip();
        if (layer != nullptr) {
            target.SetTransform(transform);
            target.PopLayer();
            layer->Release();
        }
    }

    HRESULT draw_frame(ID2D1RenderTarget& target, const Win32Layer* band = nullptr,
                       bool clear_background = true,
                       const std::vector<NodeId>* composition_groups = nullptr) {
        ComPtr<ID2D1SolidColorBrush> brush;
        const HRESULT result = target.CreateSolidColorBrush(D2D1_COLOR_F{1, 1, 1, 1}, brush.GetAddressOf());
        if (FAILED(result)) return result;

        const auto draw_roots = [&](const std::vector<NodeId>* paint_nodes) {
            for (const auto root_id : roots) {
                draw_node(target, *brush.Get(), require_node(root_id), D2D1::Matrix3x2F::Identity(),
                          paint_nodes, composition_groups);
            }
        };
        band_nodes_scratch.clear();
        band_overlays_scratch.clear();
        if (band) {
            band_nodes_scratch.assign(band->paint_nodes.begin(), band->paint_nodes.end());
            std::sort(band_nodes_scratch.begin(), band_nodes_scratch.end());
            band_overlays_scratch.assign(band->overlay_nodes.begin(), band->overlay_nodes.end());
            std::sort(band_overlays_scratch.begin(), band_overlays_scratch.end());
        }
        target.BeginDraw();
        const bool transparent = !clear_background ||
                                 (backdrop != WinBackdrop::None && backdrop != WinBackdrop::Automatic);
        target.Clear(transparent ? D2D1_COLOR_F{0, 0, 0, 0}
                                 : D2D1_COLOR_F{0.08f, 0.08f, 0.09f, 1});
        if (!band || !band_nodes_scratch.empty()) draw_roots(band ? &band_nodes_scratch : nullptr);
        if (!band_overlays_scratch.empty()) draw_roots(&band_overlays_scratch);
        return target.EndDraw();
    }

    bool paint_layered() {
        RECT client{};
        if (!GetClientRect(hwnd, &client)) return false;
        const D2D1_SIZE_U pixel_size{static_cast<UINT32>(client.right), static_cast<UINT32>(client.bottom)};
        if (!pixel_size.width || !pixel_size.height) return true;
        if (!layered) {
            auto graphics = std::make_unique<LayeredGraphics>();
            if (!graphics->initialize(hwnd)) return false;
            layered = std::move(graphics);
            release_render_target();
        }
        size_t band_count = 0;
        group_ids_scratch.clear();
        for (const auto& layer : layers) {
            if (layer.kind == Win32LayerKind::Direct2D) ++band_count;
            else if (layer.kind == Win32LayerKind::OpacityGroup) group_ids_scratch.push_back(layer.node_id);
        }
        std::sort(group_ids_scratch.begin(), group_ids_scratch.end());
        group_ids_scratch.erase(std::unique(group_ids_scratch.begin(), group_ids_scratch.end()),
                                group_ids_scratch.end());
        if (FAILED(layered->root->RemoveAllVisuals()) || !layered->prepare_groups(group_ids_scratch) ||
            !layered->prepare_bands(pixel_size, band_count)) {
            return false;
        }

        size_t band_index = 0;
        for (const auto& layer : layers) {
            IDCompositionVisual* visual = nullptr;
            if (layer.kind == Win32LayerKind::Direct2D) {
                auto& band = layered->bands[band_index];
                layered->d2d->SetTarget(band.bitmap.Get());
                layered->d2d->SetDpi(static_cast<float>(dpi), static_cast<float>(dpi));
                const HRESULT draw = draw_frame(*layered->d2d.Get(), &layer, band_index == 0, &group_ids_scratch);
                layered->d2d->SetTarget(nullptr);
                if (FAILED(draw)) return false;
                const HRESULT result = band.chain->Present(0, DXGI_PRESENT_DO_NOT_WAIT);
                if (result == DXGI_ERROR_WAS_STILL_DRAWING) {
                    if (hwnd) InvalidateRect(hwnd, nullptr, FALSE);
                } else if (FAILED(result)) return false;
                visual = band.visual.Get();
                ++band_index;
            } else if (layer.kind == Win32LayerKind::OpacityGroup) {
                auto& group = layered->groups[layer.node_id];
                if (!group.visual && !group.create(*layered->composition.Get())) return false;
                if (FAILED(group.effect->SetOpacity(layer.opacity))) return false;
                visual = group.visual.Get();
            } else {
                auto& surface = *surfaces.at(layer.node_id);
                if (!prepare_external(layer, surface)) return false;
                visual = surface.visual->parent.Get();
            }
            // Appending each child above its predecessors preserves paint order.
            auto* parent = layer.parent_group == kNoNode ? layered->root.Get()
                : layered->groups.at(layer.parent_group).visual.Get();
            if (FAILED(parent->AddVisual(visual, TRUE, nullptr))) return false;
        }
        (void)present_gpu_frames();
        return SUCCEEDED(layered->composition->Commit());
    }

    void paint_frame() {
        if (!layers.empty()) {
            if (paint_layered()) return;
            release_layered();
        }
        if (ensure_render_target() && draw_frame(*render_target) == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
            release_render_target();
        }
    }

    void paint_client(HDC dc) {
        RECT bounds{};
        if (dc == nullptr || d2d_factory == nullptr || !GetClientRect(hwnd, &bounds)) return;
        const auto properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
            static_cast<float>(dpi), static_cast<float>(dpi));
        ID2D1DCRenderTarget* target = nullptr;
        if (FAILED(d2d_factory->CreateDCRenderTarget(&properties, &target))) return;
        if (SUCCEEDED(target->BindDC(dc, &bounds))) (void)draw_frame(*target);
        target->Release();
    }
#endif

    [[nodiscard]] float property_value(const Win32ContractNode& node, PropertyId property) const {
        switch (property) {
        case PropertyId::Opacity: return node.composite.opacity;
        case PropertyId::ScrollX: return node.composite.scroll_x;
        case PropertyId::ScrollY: return node.composite.scroll_y;
        default: throw std::invalid_argument("property is not compositor-animated");
        }
    }

    void set_property_value(Win32ContractNode& node, PropertyId property, float value) {
        switch (property) {
        case PropertyId::Opacity: node.composite.opacity = value; break;
        case PropertyId::ScrollX: node.composite.scroll_x = value; break;
        case PropertyId::ScrollY: node.composite.scroll_y = value; break;
        default: throw std::invalid_argument("property is not compositor-animated");
        }
    }

    void apply_op(const kova::ui::MountBatch& batch, const KovaMountOp& op) {
        const auto opcode = static_cast<kova::ui::MountOpcode>(op.opcode);
        const auto tier = dirty_tier_for(op.opcode);
        ++frame.operations;
        ++frame.dirty_tier_ops[static_cast<size_t>(tier)];
        switch (opcode) {
        case kova::ui::MountOpcode::CreateNode: {
            const auto& create = op.payload.create;
            require(op.node_id != kNoNode && !nodes.contains(op.node_id),
                    "invalid or duplicate Win32 node ID");
            require(create.primitive <= static_cast<uint8_t>(PrimitiveKind::Overlay),
                    "unknown Win32 primitive");
            require(ui::valid_role(static_cast<Role>(create.role)), "unknown Win32 role");
            require((create.boundary_flags & ~uint8_t{0x03}) == 0,
                    "unknown Win32 boundary flags");
            require(create.placement.parent == kNoNode || nodes.contains(create.placement.parent),
                    "unknown Win32 parent node");
            require(create.placement.parent != kNoNode || create.placement.before == kNoNode,
                    "root nodes cannot have a sibling anchor");
            std::string name = std::string(batch.string(create.name));
            Win32ContractNode node;
            node.id = op.node_id;
            node.parent = create.placement.parent;
            node.structural_slot_id = create.structural_slot_id;
            node.boundary_flags = create.boundary_flags;
            node.repaint_layer = (create.boundary_flags & BOUNDARY_REPAINT_LAYER) != 0;
            node.primitive = static_cast<PrimitiveKind>(create.primitive);
            node.role = static_cast<Role>(create.role);
            node.surface = win32_surface(node.primitive);
            node.uia = win32_uia_role(node.role);
            node.accessibility = ui::mount_accessibility(batch, create);
            if (node.accessibility.heading_level) node.uia.heading_level = *node.accessibility.heading_level;
            node.name = std::move(name);
            node.name_utf16 = utf8_to_utf16(node.name);
            auto [inserted, added] = nodes.emplace(op.node_id, std::move(node));
            require(added, "duplicate Win32 node ID");
            try {
                insert_child(create.placement.parent, op.node_id, create.placement.before);
            } catch (...) {
                nodes.erase(inserted);
                throw;
            }
            break;
        }
        case kova::ui::MountOpcode::RemoveNode:
            (void)erase_subtree(op.node_id);
            break;
        case kova::ui::MountOpcode::MoveNode: {
            const auto& move = op.payload.move;
            auto& node = require_node(op.node_id);
            require(move.parent != kNoNode && node.parent == move.parent,
                    "Win32 MoveNode reparents a node");
            reorder_child(move.parent, op.node_id, move.before);
            break;
        }
        case kova::ui::MountOpcode::SetComposite: {
            auto& node = require_node(op.node_id);
            require(finite_composite(op.payload.composite), "invalid Win32 composite");
            node.composite = op.payload.composite;
            std::erase_if(transitions, [&](const Win32Transition& transition) {
                return transition.node_id == op.node_id;
            });
            break;
        }
        case kova::ui::MountOpcode::SetPaint: {
            auto& node = require_node(op.node_id);
            require(finite_paint(op.payload.paint), "invalid Win32 paint");
            (void)checked_backdrop(op.payload.paint.backdrop);
            node.paint = op.payload.paint;
            break;
        }
        case kova::ui::MountOpcode::SetBounds:
            require(finite_rect(op.payload.bounds.rect) &&
                        op.payload.bounds.rect.w >= 0 && op.payload.bounds.rect.h >= 0 &&
                        std::isfinite(op.payload.bounds.border_width) &&
                        op.payload.bounds.border_width >= 0,
                    "invalid Win32 bounds");
            {
                auto& node = require_node(op.node_id);
                node.bounds = op.payload.bounds.rect;
                node.border_width = op.payload.bounds.border_width;
                node.paint_order = op.payload.bounds.paint_order;
            }
            break;
        case kova::ui::MountOpcode::SetText: {
            auto& node = require_node(op.node_id);
            const auto& text = op.payload.text;
            require(std::isfinite(text.font_size) && text.font_size > 0,
                    "invalid Win32 text");
            TextUpdate update{std::string(batch.string(text.text)), batch.prepared_text(text),
                              text.font_token, text.font_size, text.origin_x, text.origin_y,
                              text.tabular_nums ? ui::FontVariantNumeric::TabularNums : ui::FontVariantNumeric::Normal};
            if (node.surface == Win32Surface::Input && human_editing(node.id)) {
                pending_text.insert_or_assign(node.id, std::move(update));
                break;
            }
            pending_text.erase(node.id);
            set_text(node, std::move(update));
            ++frame.text_updates;
            break;
        }
        case kova::ui::MountOpcode::SetRepaintLayer:
            require(op.payload.repaint_layer <= 1, "invalid Win32 repaint layer flag");
            require_node(op.node_id).repaint_layer = op.payload.repaint_layer != 0;
            break;
        case kova::ui::MountOpcode::SetTextSpans:
            require_node(op.node_id).text_spans = batch.text_spans(op.payload.text_spans);
            break;
        case kova::ui::MountOpcode::SetName: {
            auto& node = require_node(op.node_id);
            const std::string name(batch.string(op.payload.name));
            node.name_utf16 = utf8_to_utf16(name);
            node.name = name;
            break;
        }
        }
    }

    void apply_owned(const kova::ui::MountBatch& batch) {
        frame = {};
#ifdef _WIN32
        std::vector<NodeId> text_updates;
#endif
        for (uint32_t index = 0; index < batch.size(); ++index) {
            const auto op = batch.op(index);
#ifdef _WIN32
            const auto prior_updates = frame.text_updates;
#endif
            apply_op(batch, op);
#ifdef _WIN32
            if (frame.text_updates != prior_updates && editors.contains(op.node_id))
                text_updates.push_back(op.node_id);
#endif
        }
#ifdef _WIN32
        for (uint32_t index = 0; index < batch.size(); ++index) {
            const auto op = batch.op(index);
            if (op.opcode != KOVA_MOUNT_SET_BOUNDS && op.opcode != KOVA_MOUNT_SET_TEXT) continue;
            if (const auto found = nodes.find(op.node_id); found != nodes.end()) sync_legacy_text(found->second);
        }
#endif
        finish_frame();
#ifdef _WIN32
        // Native text notifications can call the renderer synchronously. Wait
        // until the retained frame is complete before sending any of them.
        for (const auto id : text_updates) {
            const auto editor = editors.find(id);
            if (editor != editors.end() && !human_editing(id)) {
                const auto text = require_node(id).text_utf16;
                SetWindowTextW(editor->second.window, reinterpret_cast<LPCWSTR>(text.c_str()));
            }
        }
#endif
    }
};

Win32NativeHost::Win32NativeHost(Win32HostOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

Win32NativeHost::~Win32NativeHost() = default;
Win32NativeHost::Win32NativeHost(Win32NativeHost&&) noexcept = default;
Win32NativeHost& Win32NativeHost::operator=(Win32NativeHost&&) noexcept = default;

void Win32NativeHost::apply(const kova::ui::MountBatch& batch) {
    if (batch.bytes().empty()) return;
    ++impl_->accessibility_revision;
    if (batch.virtual_accessibility()) impl_->accessibility_scene = batch.virtual_accessibility();
#ifdef _WIN32
    if (batch.size() == 0 && win_input(impl_->hwnd)) {
        refresh_input_cursor(impl_->hwnd);
        return;
    }
#endif
    impl_->apply_owned(batch);
#ifdef _WIN32
    refresh_input_cursor(impl_->hwnd);
#endif
}

void Win32NativeHost::apply(std::span<const std::byte> bytes) {
    if (bytes.empty()) return;
    apply(kova::ui::MountBatch{bytes});
}

void Win32NativeHost::reset() {
    ++impl_->accessibility_revision;
    impl_->accessibility_scene.reset();
    while (!impl_->agent_nodes.empty()) impl_->unmount_agent_node(impl_->agent_nodes.begin()->first);
    impl_->edit_states.clear();
    impl_->pending_text.clear();
    impl_->clear_surfaces();
#ifdef _WIN32
    impl_->clear_text_focus(false);
    for (const auto& [id, editor] : impl_->editors) {
        (void)editor;
        impl_->revoke_hatch(id);
    }
    impl_->editors.clear();
#endif
    impl_->text_inputs.clear();
    impl_->nodes.clear();
    impl_->roots.clear();
    impl_->visual_ids.clear();
    impl_->visuals.clear();
    impl_->transitions.clear();
    impl_->frame = {};
    impl_->frames = 0;
    impl_->operations = 0;
    impl_->next_visual_id = 1;
    impl_->backdrop = impl_->configured_backdrop;
    impl_->sync_native_frame();
}

void Win32NativeHost::set_dpi(uint32_t dpi) {
    require(dpi >= 48 && dpi <= 960, "invalid Win32 DPI");
    if (impl_->dpi == dpi) return;
    impl_->dpi = dpi;
    ++impl_->accessibility_revision;
    impl_->recompute_geometry();
    impl_->rebuild_visuals(false);
    impl_->sync_native_frame();
}

uint32_t Win32NativeHost::dpi() const noexcept { return impl_->dpi; }

float Win32NativeHost::dpi_scale() const noexcept { return impl_->scale(); }

float Win32NativeHost::logical_to_physical(float logical) const noexcept {
    return impl_->physical_edge(logical);
}

float Win32NativeHost::physical_to_logical(float physical) const noexcept {
    return physical / impl_->scale();
}

void Win32NativeHost::set_backdrop(WinBackdrop backdrop) {
    (void)checked_backdrop(static_cast<uint32_t>(backdrop));
    impl_->configured_backdrop = backdrop;
    impl_->backdrop = backdrop;
    impl_->sync_native_frame();
}

WinBackdrop Win32NativeHost::backdrop() const noexcept { return impl_->backdrop; }

int32_t Win32NativeHost::dwm_systembackdrop_type() const noexcept {
    return dwm_system_backdrop_type(impl_->backdrop);
}

NodeId Win32NativeHost::root() const noexcept {
    return impl_->roots.empty() ? kNoNode : impl_->roots.front();
}

std::vector<NodeId> Win32NativeHost::root_ids() const { return impl_->roots; }

const Win32ContractNode* Win32NativeHost::node(NodeId id) const noexcept {
    const auto found = impl_->nodes.find(id);
    return found == impl_->nodes.end() ? nullptr : &found->second;
}

std::vector<Win32ContractNode> Win32NativeHost::nodes() const {
    auto order = impl_->preorder();
    std::vector<Win32ContractNode> result;
    result.reserve(order.size());
    for (const auto* node : order) result.push_back(*node);
    return result;
}

void Win32NativeHost::set_gpu_view(NodeId id, std::shared_ptr<ui::GpuViewHost> view) {
    (void)impl_->require_node(id);
    if (view) {
        const auto& bindings = impl_->edit_surfaces();
        auto current = bindings.find(id);
        if (current != bindings.end() && current->second->gpu == view) return;
        if (std::ranges::any_of(bindings, [&](const auto& entry) {
            return entry.second->gpu == view;
        })) throw std::invalid_argument("GpuViewHost is already mounted");
        auto surface = std::make_shared<Impl::ExternalSurface>();
        surface->gpu = std::move(view);
        impl_->replace_surface(id, std::move(surface));
    } else {
        impl_->replace_surface(id, nullptr);
    }
    impl_->sync_native_frame();
}

void Win32NativeHost::set_webview2_visual(NodeId id, Win32WebView2Binding binding) {
    (void)impl_->require_node(id);
    if (binding) {
        auto surface = std::make_shared<Impl::ExternalSurface>();
        surface->webview = std::move(binding);
        impl_->replace_surface(id, std::move(surface));
    } else {
        impl_->replace_surface(id, nullptr);
    }
    impl_->sync_native_frame();
}

std::vector<Win32Layer> Win32NativeHost::composition_layers() const {
    return impl_->composition_layers();
}

ui::Hatch<ui::Win32View> Win32NativeHost::hatch(NodeId id) {
#ifdef _WIN32
    HWND window = impl_->hwnd;
    if (id != kNoNode) {
        const auto editor = impl_->editors.find(id);
        window = editor == impl_->editors.end() ? nullptr : editor->second.window;
    }
    if (window && IsWindow(window)) {
        auto& key = impl_->hatch_keys[id];
        if (!key.key()) key = impl_->hatches.publish<ui::Win32View>(reinterpret_cast<uintptr_t>(window));
        return key;
    }
    impl_->revoke_hatch(id);
#else
    (void)id;
#endif
    return {};
}

std::span<const Win32CompositionVisual> Win32NativeHost::visuals() const noexcept {
    return impl_->visuals;
}

std::string Win32NativeHost::Impl::accessibility_tree_json() const {
    const auto projections = project_virtual_accessibility();
    if (!projections || roots.empty()) return "null";
    std::ostringstream out;
    out.imbue(std::locale::classic());
    std::function<void(NodeId)> visit = [&](NodeId id) {
        const auto& node = require_node(id);
        out << "{\"node_id\":" << id << ",\"role\":";
        json_string(out, win32_role_name(node.role));
        out << ",\"name\":";
        json_string(out, node.name);
        ui::write_accessibility_metadata(out, node.accessibility);
        out << ",\"children\":[";
        for (size_t index = 0; index < node.children.size(); ++index) {
            if (index != 0) out << ',';
            visit(node.children[index]);
        }
        if (const auto virtual_children = projections->find(id); virtual_children != projections->end()) {
            bool comma = !node.children.empty();
            for (const auto& fragment : virtual_children->second) {
                if (comma) out << ',';
                comma = true;
                ui::write_virtual_accessibility(out, fragment);
            }
        }
        out << "]}";
    };
    if (roots.size() == 1) {
        visit(roots.front());
    } else {
        out << '[';
        for (size_t index = 0; index < roots.size(); ++index) {
            if (index != 0) out << ',';
            visit(roots[index]);
        }
        out << ']';
    }
    return out.str();
}

std::string Win32NativeHost::accessibility_tree_json() const {
    return impl_->accessibility_tree_json();
}

void Win32NativeHost::set_text_edit_state(NodeId id, Win32TextEditState state) {
    require(impl_->require_node(id).surface == Win32Surface::Input, "node is not an input");
    if (state == Win32TextEditState{}) impl_->edit_states.erase(id);
    else impl_->edit_states.insert_or_assign(id, state);
    impl_->reconcile_pending_text(id);
}

Win32TextEditState Win32NativeHost::text_edit_state(NodeId id) const {
    return impl_->text_edit_state(id);
}

bool Win32NativeHost::human_editing(NodeId id) const {
    return impl_->human_editing(id);
}

bool Win32NativeHost::bind_native_editor(NodeId id, void* editor, void* tsf_context) {
#ifdef _WIN32
    if (editor == nullptr) {
        if (impl_->editors.erase(id) == 0) return false;
        impl_->revoke_hatch(id);
        invalidate();
        return true;
    }
    require(impl_->require_node(id).surface == Win32Surface::Input, "node is not an input");
    const auto window = static_cast<HWND>(editor);
    if (impl_->hwnd == nullptr || !IsChild(impl_->hwnd, window) || !IsWindowUnicode(window) ||
        GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;

    auto* context = static_cast<ITfContext*>(tsf_context);
    std::shared_ptr<ITfContext> retained;
    if (context != nullptr) {
        context->AddRef();
        retained.reset(context, [](ITfContext* value) { value->Release(); });
    }
    const auto previous = impl_->editors.find(id);
    if (previous != impl_->editors.end() && previous->second.window != window) impl_->revoke_hatch(id);
    impl_->editors.insert_or_assign(id, Impl::NativeEditor{window, std::move(retained)});
    invalidate();
    return true;
#else
    (void)id;
    (void)editor;
    (void)tsf_context;
    return false;
#endif
}

bool bind_input(Win32NativeHost& host, std::weak_ptr<ui::SimWindow> scene) {
#ifdef _WIN32
    const auto window = static_cast<HWND>(host.native_window_handle());
    if (!window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;
    const auto next = scene.lock();
    if (const auto input = win_input(window)) {
        const auto previous = input->scene.lock();
        if (previous && previous == next) return true;
        const auto scale = host.dpi() / 96.0f;
        const auto point = input->point;
        // ReleaseCapture sends WM_CAPTURECHANGED synchronously.
        input->scene.reset();
        if (GetCapture() == window) ReleaseCapture();
        input->consumed_scan = 0;
        input->click_button = ui::PointerButton::None;
        input->scene = std::move(scene);
        if (previous && previous->has_pointer_capture()) {
            try { previous->pointer_event({ui::PointerKind::Cancel, point.x / scale, point.y / scale}); }
            catch (...) {}
        }
        refresh_input_cursor(window);
        return true;
    }
    if (!next) {
        if (GetCapture() == window) ReleaseCapture();
        return true;
    }
    auto binding = std::make_unique<WinInputBinding>(std::make_shared<WinRichInput>());
    (*binding)->scene = std::move(scene);
    if (!SetPropW(window, kRichInputProperty, binding.get())) return false;
    binding.release();
    refresh_input_cursor(window);
    return true;
#else
    (void)host;
    (void)scene;
    return false;
#endif
}

ui::Transfer host_transfer(Win32NativeHost&) {
#ifdef _WIN32
    return {
        .write_clipboard = [](const ui::TransferData& data) {
            detail::OleApartment apartment;
            if (!apartment) return false;
            const auto object = detail::make_clipboard_object(data);
            return object && SUCCEEDED(OleSetClipboard(object.Get())) && SUCCEEDED(OleFlushClipboard());
        },
        .read_clipboard = [](ui::TransferRead complete) {
            detail::OleApartment apartment;
            Microsoft::WRL::ComPtr<IDataObject> object;
            if (!apartment || FAILED(OleGetClipboard(&object)) || !object) {
                complete(std::nullopt);
                return;
            }
            complete(detail::read_clipboard_object(*object.Get()));
        },
    };
#else
    return {};
#endif
}

bool bind_drop_target(Win32NativeHost& host, std::weak_ptr<ui::SimWindow> scene) {
#ifdef _WIN32
    const auto window = static_cast<HWND>(host.native_window_handle());
    if (!window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;
    if (scene.expired()) {
        if (auto* state = detail::WinTransferState::find(window)) state->unbind_drop(window);
        return true;
    }
    auto* state = detail::WinTransferState::get(window);
    if (!state) return false;
    if (state->target) {
        state->target->set_scene(std::move(scene));
        return true;
    }
    auto apartment = std::make_unique<detail::OleApartment>();
    if (!*apartment) return false;
    Microsoft::WRL::ComPtr<detail::NativeDropTarget> target;
    target.Attach(new detail::NativeDropTarget(window, +[](HWND window) noexcept {
        return window_dpi(window) / 96.0f;
    }, std::move(scene)));
    if (FAILED(RegisterDragDrop(window, target.Get()))) return false;
    state->target = std::move(target);
    state->target_apartment = std::move(apartment);
    return true;
#else
    (void)host;
    (void)scene;
    return false;
#endif
}

bool set_drag_data(Win32NativeHost& host, const ui::TransferData& data) {
#ifdef _WIN32
    const auto window = static_cast<HWND>(host.native_window_handle());
    if (!window || GetWindowThreadProcessId(window, nullptr) != GetCurrentThreadId()) return false;
    if (data.empty()) {
        if (auto* state = detail::WinTransferState::find(window)) state->pending_drag.Reset();
        return true;
    }
    auto object = detail::make_clipboard_object(data);
    if (!object) return false;
    auto* state = detail::WinTransferState::get(window);
    if (!state) return false;
    state->pending_drag = std::move(object);
    return true;
#else
    (void)host;
    (void)data;
    return false;
#endif
}

bool Win32NativeHost::bind_text_input(NodeId id, std::shared_ptr<const ui::TextInputClient> client) {
    const auto* surface = node(id);
    if (!surface || (surface->primitive != PrimitiveKind::Canvas && surface->primitive != PrimitiveKind::View) ||
        (client && !client->complete())) return false;
    const auto previous = impl_->text_inputs.find(id);
    if (previous != impl_->text_inputs.end() && previous->second == client) return true;
    if (client) impl_->text_inputs.insert_or_assign(id, std::move(client));
    else impl_->text_inputs.erase(id);
#ifdef _WIN32
    if (impl_->text_focus == id) impl_->clear_text_focus(true);
#endif
    return true;
}

bool Win32NativeHost::focus_text_input(NodeId id) {
#ifdef _WIN32
    if (id == kNoNode) {
        impl_->clear_text_focus(true);
        return true;
    }
    const auto found = impl_->text_inputs.find(id);
    const auto window = impl_->hwnd;
    if (found == impl_->text_inputs.end() || !window ||
        impl_->options.window_mode != Win32WindowMode::Interactive) return false;
    if (impl_->text_focus != id) {
        const auto client = found->second;
        impl_->clear_text_focus(true);
        const auto live = impl_->text_inputs.find(id);
        if (impl_->hwnd != window || live == impl_->text_inputs.end() ||
            live->second != client || impl_->text_context) return false;
        impl_->text_context.Attach(new Win32TextContext(window, impl_->scale(), client));
        impl_->text_focus = id;
    }
    if (GetFocus() != window) SetFocus(window);
    if (GetFocus() == window && impl_->text_focus == id) {
        impl_->refresh_text_geometry();
        return true;
    }
    if (impl_->text_focus == id) impl_->clear_text_focus(false);
#else
    (void)id;
#endif
    return false;
}

bool Win32NativeHost::text_input_composing(NodeId id) const {
#ifdef _WIN32
    return impl_->text_input_composing(id);
#else
    (void)id;
    return false;
#endif
}

#ifdef _WIN32
ITfContextOwner* Win32NativeHost::text_input_context_owner(NodeId id) const noexcept {
    if (!impl_->text_context || impl_->text_focus != id || GetFocus() != impl_->hwnd) return nullptr;
    const auto owner = impl_->text_context.Get();
    owner->AddRef();
    return owner;
}
#endif

Win32AgentBridge& Win32NativeHost::install_agent_bridge(std::string_view trusted_view_hir,
                                                       std::string_view sidecar,
                                                       ui::AgentHost callbacks) {
    require(!impl_->agent, "Win32 agent bridge is already installed");
    impl_->agent = std::make_unique<Win32AgentBridge>(trusted_view_hir, sidecar,
                                                     impl_->agent_callbacks(std::move(callbacks)));
    return *impl_->agent;
}

Win32AgentBridge& Win32NativeHost::install_agent_bridge(
    std::span<const uint8_t> trusted_kview, const view_backend::ViewHostRegistry& registry,
    bool sandbox_mode, std::string_view sidecar, ui::AgentHost callbacks) {
    require(!impl_->agent, "Win32 agent bridge is already installed");
    impl_->agent = std::make_unique<Win32AgentBridge>(trusted_kview, registry, sandbox_mode, sidecar,
                                                     impl_->agent_callbacks(std::move(callbacks)));
    return *impl_->agent;
}

Win32AgentBridge* Win32NativeHost::agent_bridge() noexcept { return impl_->agent.get(); }

ui::AgentHandle Win32NativeHost::mount_agent_node(NodeId id, ui::AgentMount mount) {
    require(impl_->agent != nullptr, "Win32 agent bridge is not installed");
    require(impl_->require_node(id).structural_slot_id == mount.structural_slot_id,
            "agent descriptor does not match Win32 node slot");
#ifdef _WIN32
    if (mount.dispatch) {
        mount.dispatch = [host = impl_.get(), id, dispatch = std::move(mount.dispatch)](
                             const ui::AgentInvocation& call, std::stop_token cancel) {
            if (call.change.source == ui::ChangeSource::Agent && host->text_input_composing(id)) {
                return ui::AgentDispatch{.error = "text input composition active; retry the action after it ends"};
            }
            return dispatch(call, cancel);
        };
    }
#endif
    const auto [entry, inserted] = impl_->agent_nodes.try_emplace(id);
    require(inserted, "Win32 node already has an agent binding");
    try {
        entry->second = impl_->agent->mount(std::move(mount));
    } catch (...) {
        impl_->agent_nodes.erase(entry);
        throw;
    }
    return entry->second;
}

bool Win32NativeHost::unmount_agent_node(NodeId id) { return impl_->unmount_agent_node(id); }

void Win32NativeHost::animate(NodeId node_id, PropertyId property, float target) {
    require(std::isfinite(target), "invalid Win32 spring target");
    auto& node = impl_->require_node(node_id);
    const float current = impl_->property_value(node, property);
    const auto found = std::find_if(impl_->transitions.begin(), impl_->transitions.end(),
                                    [&](const Win32Transition& transition) {
                                        return transition.node_id == node_id &&
                                               transition.property == property;
                                    });
    if (found != impl_->transitions.end()) {
        found->spring.set_target(target);
        return;
    }
    impl_->transitions.push_back({node_id, property,
                                  Win32Spring{current, 0, target, 220, 26}});
}

size_t Win32NativeHost::step_animations(uint32_t steps) {
    if (impl_->transitions.empty()) return 0;
    for (uint32_t step = 0; step < steps; ++step) {
        for (auto& transition : impl_->transitions) {
            (void)step_win32_spring(transition.spring);
            auto found = impl_->nodes.find(transition.node_id);
            if (found != impl_->nodes.end()) {
                impl_->set_property_value(found->second, transition.property,
                                          transition.spring.value);
            }
        }
    }
    impl_->rebuild_visuals(false);
    impl_->sync_native_frame();
    return static_cast<size_t>(std::count_if(
        impl_->transitions.begin(), impl_->transitions.end(),
        [](const Win32Transition& transition) { return !transition.spring.settled(); }));
}

std::vector<Win32Transition> Win32NativeHost::transitions() const {
    return impl_->transitions;
}

void Win32NativeHost::clear_animations() noexcept { impl_->transitions.clear(); }

const Win32FrameStats& Win32NativeHost::last_frame() const noexcept { return impl_->frame; }

uint64_t Win32NativeHost::total_frames() const noexcept { return impl_->frames; }

uint64_t Win32NativeHost::total_operations() const noexcept { return impl_->operations; }

bool Win32NativeHost::create_window() {
#ifdef _WIN32
    return impl_->create_native_window();
#else
    return false;
#endif
}

void Win32NativeHost::close_window() noexcept {
#ifdef _WIN32
    impl_->close_native_window();
#endif
}

bool Win32NativeHost::window_created() const noexcept {
#ifdef _WIN32
    return impl_->native_window_created;
#else
    return false;
#endif
}

void* Win32NativeHost::native_window_handle() const noexcept {
#ifdef _WIN32
    return reinterpret_cast<void*>(impl_->hwnd);
#else
    return nullptr;
#endif
}

bool Win32NativeHost::show_window(int command) noexcept {
#ifdef _WIN32
    if (impl_->hwnd == nullptr) return false;
    const auto policy = win32_window_policy(impl_->options.window_mode);
    if (policy.extended_style != 0) {
        // ShowWindow may use STARTUPINFO for the first call in a process.
        // SetWindowPos enforces the SW_SHOWNOACTIVATE policy even in that case.
        const UINT visibility = policy.show_command(command) == SW_HIDE ? SWP_HIDEWINDOW : SWP_SHOWWINDOW;
        if (!SetWindowPos(impl_->hwnd, nullptr, 0, 0, 0, 0,
                          SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | visibility)) return false;
    } else {
        ShowWindow(impl_->hwnd, command);
    }
    UpdateWindow(impl_->hwnd);
    return true;
#else
    (void)command;
    return false;
#endif
}

int Win32NativeHost::pump_messages(bool block) {
#ifdef _WIN32
    if (impl_->hwnd == nullptr) return 0;
    MSG message{};
    if (block) {
        const BOOL result = GetMessageW(&message, nullptr, 0, 0);
        if (result <= 0) return result == 0 ? 0 : -1;
        Impl::dispatch_native_message(message);
        return 1;
    }
    int count = 0;
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) break;
        Impl::dispatch_native_message(message);
        ++count;
    }
    return count;
#else
    (void)block;
    return 0;
#endif
}

bool Win32NativeHost::dwm_backdrop_applied() const noexcept {
#ifdef _WIN32
    return impl_->backdrop_applied;
#else
    return false;
#endif
}

void Win32NativeHost::invalidate() {
#ifdef _WIN32
    if (impl_->hwnd != nullptr) InvalidateRect(impl_->hwnd, nullptr, FALSE);
#endif
}

} // namespace kova::ui_host
