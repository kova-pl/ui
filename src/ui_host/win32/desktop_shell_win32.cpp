// Windows Desktop OS Shell integration (KOV-1780):
// ShellExecuteW open_url, SHOpenFolderAndSelectItems reveal,
// RegisterHotKey/UnregisterHotKey (via Message-Only HWND sink),
// EnumDisplayMonitors + GetDpiForMonitor (logical px),
// and AppsUseLightTheme / HighContrast registry watch.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif
#ifndef ERROR_HOTKEY_ALREADY_REGISTERED
#define ERROR_HOTKEY_ALREADY_REGISTERED 1409L
#endif
#endif

extern "C" {

enum {
    KOVA_SHELL_OK = 0,
    KOVA_SHELL_ERR_INVALID_ARG = -1,
    KOVA_SHELL_ERR_DISALLOWED_URL = -2,
    KOVA_SHELL_ERR_SHORTCUT_CONFLICT = -3,
    KOVA_SHELL_ERR_NOT_FOUND = -4,
    KOVA_SHELL_ERR_OS_FAILURE = -5,
    KOVA_SHELL_ERR_UNSUPPORTED = -6,
};

enum {
    KOVA_APPEARANCE_LIGHT = 0,
    KOVA_APPEARANCE_DARK = 1,
    KOVA_APPEARANCE_HIGH_CONTRAST = 2,
};

enum {
    KOVA_MOD_SHIFT = 1,
    KOVA_MOD_CTRL = 2,
    KOVA_MOD_ALT = 4,
    KOVA_MOD_SUPER = 8,
};

typedef struct kova_display_metrics_c {
    uint64_t display_id;
    float x;
    float y;
    float w;
    float h;
    float work_x;
    float work_y;
    float work_w;
    float work_h;
    float scale_factor;
    uint32_t primary;
    uint32_t _pad;
} kova_display_metrics_c_t;

#ifdef KOVA_DESKTOP_SHELL_TESTING
typedef struct kova_raw_win32_display_c {
    uint64_t display_id;
    int64_t left;
    int64_t top;
    int64_t right;
    int64_t bottom;
    int64_t work_left;
    int64_t work_top;
    int64_t work_right;
    int64_t work_bottom;
    float scale_factor;
    uint32_t primary;
} kova_raw_win32_display_c_t;
#endif

typedef void (*kova_appearance_callback_t)(uint32_t appearance, void* user_data);

} // extern "C"

namespace {

constexpr size_t kMaxShellInputBytes = 4096;
constexpr uint8_t kAllowedMods =
    KOVA_MOD_SHIFT | KOVA_MOD_CTRL | KOVA_MOD_ALT | KOVA_MOD_SUPER;
#ifdef _WIN32
constexpr size_t kMaxTriggeredIds = 256;
constexpr int kMaxWinHotKeyId = 0xBFFF;
#endif

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') {
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

bool is_ascii_alpha(unsigned char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_shell_metachar(unsigned char c) noexcept {
    switch (c) {
        case '`':
        case '$':
        case ';':
        case '|':
        case '<':
        case '>':
        case '"':
        case '\'':
        case '\\':
        case '(':
        case ')':
        case '{':
        case '}':
            return true;
        default:
            return false;
    }
}

bool is_path_metachar(unsigned char c) noexcept {
    if (c < 0x20 || c == 0x7f) {
        return true;
    }
    switch (c) {
        case '`':
        case '$':
        case ';':
        case '|':
        case '<':
        case '>':
        case '"':
        case '\'':
            return true;
        default:
            return false;
    }
}

bool is_local_absolute_path(std::string_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    // Single-slash POSIX absolute path (rejects UNC/network "//...").
    if (path[0] == '/') {
        return path.size() == 1 || path[1] != '/';
    }
    // Windows drive-letter absolute path "[A-Za-z]:\" or "[A-Za-z]:/" (rejects "\\..." UNC/device).
    if (path.size() >= 3 &&
        is_ascii_alpha(static_cast<unsigned char>(path[0])) &&
        path[1] == ':' &&
        (path[2] == '\\' || path[2] == '/')) {
        return true;
    }
    return false;
}

int32_t validate_url_impl(std::string_view url) noexcept {
    if (url.empty() || url.size() > kMaxShellInputBytes) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f || is_shell_metachar(c)) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
    }
    const size_t colon = url.find(':');
    if (colon == std::string_view::npos || (colon != 4 && colon != 5 && colon != 6)) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    const std::string_view scheme = url.substr(0, colon);
    if (ascii_iequals(scheme, "https") || ascii_iequals(scheme, "http")) {
        if (colon + 3 >= url.size() || url[colon + 1] != '/' || url[colon + 2] != '/') {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const char host_first = url[colon + 3];
        if (host_first == '/' || host_first == '?' || host_first == '#' ||
            host_first == '@' || host_first == ':') {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return KOVA_SHELL_OK;
    }
    if (ascii_iequals(scheme, "mailto")) {
        const std::string_view body = url.substr(colon + 1);
        if (body.empty()) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const size_t q = body.find('?');
        const std::string_view addr = (q == std::string_view::npos) ? body : body.substr(0, q);
        const size_t at = addr.find('@');
        if (at == std::string_view::npos || at == 0 || at + 1 >= addr.size()) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return KOVA_SHELL_OK;
    }
    return KOVA_SHELL_ERR_DISALLOWED_URL;
}

int32_t validate_win32_path_impl(std::string_view path) noexcept {
    if (path.empty() || path.size() > kMaxShellInputBytes) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    if (!is_local_absolute_path(path)) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
    for (unsigned char c : path) {
        if (is_path_metachar(c)) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
    }
    return KOVA_SHELL_OK;
}

struct RawWin32Display {
    uint64_t display_id = 0;
    int64_t left = 0;
    int64_t top = 0;
    int64_t right = 0;
    int64_t bottom = 0;
    int64_t work_left = 0;
    int64_t work_top = 0;
    int64_t work_right = 0;
    int64_t work_bottom = 0;
    float scale_factor = 1.0f;
    uint32_t primary = 0;
};

float sanitize_display_scale(float scale) noexcept {
    return (std::isfinite(scale) && scale > 0.0f) ? scale : 1.0f;
}

// Normalizes physical Win32 virtual-screen monitor rectangles into a single unified
// logical coordinate space anchored at the primary monitor's origin (0, 0) and
// scaled by a single uniform reference DPI (the primary monitor's scale factor).
// Each display retains its own real scale_factor for content DPI rendering.
[[maybe_unused]] std::vector<kova_display_metrics_c_t> normalize_win32_displays(
    const std::vector<RawWin32Display>& raw) {
    std::vector<kova_display_metrics_c_t> out;
    if (raw.empty()) {
        return out;
    }

    size_t ref_idx = raw.size();
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i].right <= raw[i].left || raw[i].bottom <= raw[i].top) {
            continue;
        }
        if (ref_idx == raw.size()) {
            ref_idx = i;
        }
        if (raw[i].primary != 0) {
            ref_idx = i;
            break;
        }
    }
    if (ref_idx == raw.size()) {
        return out;
    }

    const RawWin32Display& ref = raw[ref_idx];
    const int64_t origin_x = ref.left;
    const int64_t origin_y = ref.top;
    const double base_scale = static_cast<double>(sanitize_display_scale(ref.scale_factor));

    out.reserve(raw.size());
    for (const RawWin32Display& d : raw) {
        if (d.right <= d.left || d.bottom <= d.top) {
            continue;
        }
        const float x0 = static_cast<float>(static_cast<double>(d.left - origin_x) / base_scale);
        const float y0 = static_cast<float>(static_cast<double>(d.top - origin_y) / base_scale);
        const float x1 = static_cast<float>(static_cast<double>(d.right - origin_x) / base_scale);
        const float y1 = static_cast<float>(static_cast<double>(d.bottom - origin_y) / base_scale);
        const float w = x1 - x0;
        const float h = y1 - y0;
        if (!std::isfinite(x0) || !std::isfinite(y0) ||
            !std::isfinite(w) || !std::isfinite(h) ||
            w <= 0.0f || h <= 0.0f) {
            continue;
        }

        const bool work_valid = (d.work_right > d.work_left) && (d.work_bottom > d.work_top);
        const int64_t wl = work_valid ? d.work_left : d.left;
        const int64_t wt = work_valid ? d.work_top : d.top;
        const int64_t wr = work_valid ? d.work_right : d.right;
        const int64_t wb = work_valid ? d.work_bottom : d.bottom;

        float wx = static_cast<float>(static_cast<double>(wl - origin_x) / base_scale);
        float wy = static_cast<float>(static_cast<double>(wt - origin_y) / base_scale);
        const float wx1 = static_cast<float>(static_cast<double>(wr - origin_x) / base_scale);
        const float wy1 = static_cast<float>(static_cast<double>(wb - origin_y) / base_scale);
        float ww = wx1 - wx;
        float wh = wy1 - wy;
        if (!std::isfinite(wx) || !std::isfinite(wy) ||
            !std::isfinite(ww) || !std::isfinite(wh) ||
            ww <= 0.0f || wh <= 0.0f) {
            wx = x0;
            wy = y0;
            ww = w;
            wh = h;
        }

        out.push_back(kova_display_metrics_c_t{
            d.display_id,
            x0,
            y0,
            w,
            h,
            wx,
            wy,
            ww,
            wh,
            sanitize_display_scale(d.scale_factor),
            d.primary,
            0u,
        });
    }
    return out;
}

#ifdef _WIN32

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

UINT to_win32_mods(uint8_t mods) noexcept {
    UINT out = MOD_NOREPEAT;
    if (mods & KOVA_MOD_SHIFT) out |= MOD_SHIFT;
    if (mods & KOVA_MOD_CTRL) out |= MOD_CONTROL;
    if (mods & KOVA_MOD_ALT) out |= MOD_ALT;
    if (mods & KOVA_MOD_SUPER) out |= MOD_WIN;
    return out;
}

struct WinHotKeyEntry {
    uint64_t user_id = 0;
    uint32_t key_code = 0;
    uint8_t mods = 0;
    int win_id = 0;
};

struct WinShellGlobals {
    std::mutex mu;
    std::unordered_map<uint64_t, WinHotKeyEntry> shortcuts;
    std::unordered_map<int, uint64_t> win_to_user;
    std::deque<uint64_t> triggered_ids;
    HWND hotkey_hwnd = nullptr;
    bool hotkey_class_registered = false;

    std::mutex watch_mu;
    kova_appearance_callback_t appearance_cb = nullptr;
    void* appearance_user_data = nullptr;
    std::shared_ptr<void> stop_event;
    std::thread watch_thread;
    std::atomic<uint32_t> last_appearance{KOVA_APPEARANCE_LIGHT};
};

WinShellGlobals& globals() {
    static WinShellGlobals* g = new WinShellGlobals();
    return *g;
}

void push_triggered_id_locked(WinShellGlobals& g, uint64_t user_id) {
    while (g.triggered_ids.size() >= kMaxTriggeredIds) {
        g.triggered_ids.pop_front();
    }
    g.triggered_ids.push_back(user_id);
}

LRESULT CALLBACK hotkey_sink_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    try {
        if (msg == WM_HOTKEY) {
            const int win_id = static_cast<int>(wparam);
            auto& g = globals();
            std::lock_guard<std::mutex> lock(g.mu);
            const auto it = g.win_to_user.find(win_id);
            if (it != g.win_to_user.end()) {
                push_triggered_id_locked(g, it->second);
            }
            return 0;
        }
    } catch (...) {
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

HWND ensure_hotkey_hwnd_locked(WinShellGlobals& g) noexcept {
    if (g.hotkey_hwnd != nullptr && IsWindow(g.hotkey_hwnd)) {
        return g.hotkey_hwnd;
    }
    g.hotkey_hwnd = nullptr;
    static constexpr wchar_t kClsName[] = L"KovaShellHotKeySink";
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    if (!g.hotkey_class_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &hotkey_sink_wndproc;
        wc.hInstance = hinst;
        wc.lpszClassName = kClsName;
        if (RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g.hotkey_class_registered = true;
        } else {
            return nullptr;
        }
    }
    g.hotkey_hwnd = CreateWindowExW(
        0,
        kClsName,
        L"KovaShellHotKeySink",
        0,
        0,
        0,
        0,
        0,
        HWND_MESSAGE,
        nullptr,
        hinst,
        nullptr);
    return g.hotkey_hwnd;
}

int allocate_win_hotkey_id_locked(const WinShellGlobals& g) noexcept {
    for (int id = 1; id <= kMaxWinHotKeyId; ++id) {
        if (g.win_to_user.find(id) == g.win_to_user.end()) {
            return id;
        }
    }
    return 0;
}

uint32_t query_win32_appearance() noexcept {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof(hc);
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) &&
        (hc.dwFlags & HCF_HIGHCONTRASTON) != 0) {
        return KOVA_APPEARANCE_HIGH_CONTRAST;
    }
    DWORD value = 1;
    DWORD size = sizeof(value);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    if (st == ERROR_SUCCESS && value == 0) {
        return KOVA_APPEARANCE_DARK;
    }
    return KOVA_APPEARANCE_LIGHT;
}

float query_monitor_scale(HMONITOR monitor) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static const GetDpiForMonitorFn fn = []() noexcept -> GetDpiForMonitorFn {
        HMODULE shcore = GetModuleHandleW(L"shcore.dll");
        if (shcore == nullptr) {
            shcore = LoadLibraryW(L"shcore.dll");
        }
        if (shcore == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
    }();
    if (fn != nullptr) {
        UINT dpi_x = 96;
        UINT dpi_y = 96;
        // MDT_EFFECTIVE_DPI == 0
        if (SUCCEEDED(fn(monitor, 0, &dpi_x, &dpi_y)) && dpi_x > 0) {
            return static_cast<float>(dpi_x) / 96.0f;
        }
    }
    if (HDC dc = GetDC(nullptr)) {
        const int dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
        if (dpi > 0) {
            return static_cast<float>(dpi) / 96.0f;
        }
    }
    return 1.0f;
}

struct EnumDisplaysCtx {
    std::vector<RawWin32Display> raw;
};

BOOL CALLBACK enum_monitors_proc(HMONITOR mon, HDC, LPRECT, LPARAM lparam) {
    try {
        auto* ctx = reinterpret_cast<EnumDisplaysCtx*>(lparam);
        if (ctx == nullptr) {
            return FALSE;
        }
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) {
            return TRUE;
        }
        const RECT& r = mi.rcMonitor;
        const RECT& w = mi.rcWork;
        if (r.right <= r.left || r.bottom <= r.top) {
            return TRUE;
        }
        const float scale = query_monitor_scale(mon);
        ctx->raw.push_back(RawWin32Display{
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon)),
            static_cast<int64_t>(r.left),
            static_cast<int64_t>(r.top),
            static_cast<int64_t>(r.right),
            static_cast<int64_t>(r.bottom),
            static_cast<int64_t>(w.left),
            static_cast<int64_t>(w.top),
            static_cast<int64_t>(w.right),
            static_cast<int64_t>(w.bottom),
            scale,
            static_cast<uint32_t>((mi.dwFlags & MONITORINFOF_PRIMARY) != 0 ? 1 : 0),
        });
        return TRUE;
    } catch (...) {
        return FALSE;
    }
}

void appearance_watch_loop(std::shared_ptr<void> stop_event) noexcept {
    HKEY pers_key = nullptr;
    HKEY hc_key = nullptr;
    HANDLE pers_event = nullptr;
    HANDLE hc_event = nullptr;
    try {
        if (RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                0,
                KEY_NOTIFY | KEY_QUERY_VALUE,
                &pers_key) != ERROR_SUCCESS) {
            return;
        }
        pers_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (pers_event == nullptr) {
            RegCloseKey(pers_key);
            return;
        }

        // Best-effort watch for HighContrast toggle; degrades safely if subkey is absent.
        if (RegOpenKeyExW(
                HKEY_CURRENT_USER,
                L"Control Panel\\Accessibility\\HighContrast",
                0,
                KEY_NOTIFY | KEY_QUERY_VALUE,
                &hc_key) == ERROR_SUCCESS) {
            hc_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (hc_event == nullptr) {
                RegCloseKey(hc_key);
                hc_key = nullptr;
            }
        }

        HANDLE handles[3] = {static_cast<HANDLE>(stop_event.get()), pers_event, hc_event};
        DWORD handle_count = (hc_key != nullptr && hc_event != nullptr) ? 3u : 2u;

        bool arm_pers = true;
        bool arm_hc = (handle_count == 3u);
        auto& g = globals();
        for (;;) {
            if (arm_pers) {
                if (RegNotifyChangeKeyValue(
                        pers_key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, pers_event, TRUE) !=
                    ERROR_SUCCESS) {
                    break;
                }
                arm_pers = false;
            }
            if (arm_hc && hc_key != nullptr) {
                if (RegNotifyChangeKeyValue(
                        hc_key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, hc_event, TRUE) !=
                    ERROR_SUCCESS) {
                    handle_count = 2u;
                    arm_hc = false;
                } else {
                    arm_hc = false;
                }
            }
            const DWORD wait_res = WaitForMultipleObjects(handle_count, handles, FALSE, INFINITE);
            if (wait_res == WAIT_OBJECT_0 + 1) {
                arm_pers = true;
            } else if (handle_count == 3u && wait_res == WAIT_OBJECT_0 + 2) {
                arm_hc = true;
            } else {
                break;
            }
            const uint32_t next = query_win32_appearance();
            const uint32_t prev = g.last_appearance.exchange(next, std::memory_order_acq_rel);
            if (prev != next) {
                kova_appearance_callback_t cb = nullptr;
                void* ud = nullptr;
                {
                    std::lock_guard<std::mutex> lock(g.watch_mu);
                    cb = g.appearance_cb;
                    ud = g.appearance_user_data;
                }
                if (cb != nullptr) {
                    cb(next, ud);
                }
            }
        }
    } catch (...) {
        // Never allow C++ exceptions to escape a background watch thread.
    }
    if (hc_event != nullptr) {
        CloseHandle(hc_event);
    }
    if (hc_key != nullptr) {
        RegCloseKey(hc_key);
    }
    if (pers_event != nullptr) {
        CloseHandle(pers_event);
    }
    if (pers_key != nullptr) {
        RegCloseKey(pers_key);
    }
}

#endif // _WIN32

} // namespace

extern "C" {

int32_t kova_desktop_shell_validate_url(const char* url_utf8, size_t url_len) {
    try {
        if (url_utf8 == nullptr) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        return validate_url_impl(std::string_view(url_utf8, url_len));
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

#ifdef KOVA_DESKTOP_SHELL_TESTING
size_t kova_desktop_shell_test_normalize_displays(
    const kova_raw_win32_display_c_t* raw_displays,
    size_t raw_count,
    kova_display_metrics_c_t* out_displays,
    size_t capacity) {
    try {
        if (raw_displays == nullptr && raw_count != 0) {
            return 0;
        }
        std::vector<RawWin32Display> raw;
        raw.reserve(raw_count);
        for (size_t i = 0; i < raw_count; ++i) {
            const kova_raw_win32_display_c_t& d = raw_displays[i];
            raw.push_back(RawWin32Display{
                d.display_id,
                d.left,
                d.top,
                d.right,
                d.bottom,
                d.work_left,
                d.work_top,
                d.work_right,
                d.work_bottom,
                d.scale_factor,
                d.primary,
            });
        }
        const std::vector<kova_display_metrics_c_t> normalized = normalize_win32_displays(raw);
        const size_t total = normalized.size();
        if (out_displays != nullptr && capacity != 0) {
            const size_t count = std::min(total, capacity);
            for (size_t i = 0; i < count; ++i) {
                out_displays[i] = normalized[i];
            }
        }
        return total;
    } catch (...) {
        return 0;
    }
}
#endif

int32_t kova_desktop_shell_open_url(const char* url_utf8, size_t url_len) {
    try {
        if (url_utf8 == nullptr) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        const int32_t v = validate_url_impl(std::string_view(url_utf8, url_len));
        if (v != KOVA_SHELL_OK) {
            return v;
        }
#ifdef _WIN32
        const std::wstring wide = utf8_to_wide(std::string_view(url_utf8, url_len));
        if (wide.empty()) {
            return KOVA_SHELL_ERR_DISALLOWED_URL;
        }
        HINSTANCE res = ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(res) > 32 ? KOVA_SHELL_OK : KOVA_SHELL_ERR_OS_FAILURE;
#else
        return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_reveal_in_file_manager(const char* path_utf8, size_t path_len) {
    try {
        if (path_utf8 == nullptr) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        const int32_t v = validate_win32_path_impl(std::string_view(path_utf8, path_len));
        if (v != KOVA_SHELL_OK) {
            return v;
        }
#ifdef _WIN32
        const std::wstring wide = utf8_to_wide(std::string_view(path_utf8, path_len));
        if (wide.empty()) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        if (GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return KOVA_SHELL_ERR_NOT_FOUND;
        }
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(wide.c_str());
        int32_t rc = KOVA_SHELL_ERR_OS_FAILURE;
        if (pidl != nullptr) {
            const HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
            ILFree(pidl);
            rc = SUCCEEDED(hr) ? KOVA_SHELL_OK : KOVA_SHELL_ERR_OS_FAILURE;
        }
        if (SUCCEEDED(com_hr)) {
            CoUninitialize();
        }
        return rc;
#else
        return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_register_shortcut(uint64_t id, uint32_t key_code, uint8_t mods) {
    try {
        if (id == 0 || key_code == 0 || (mods & ~kAllowedMods) != 0) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
#ifdef _WIN32
        auto& g = globals();
        std::lock_guard<std::mutex> lock(g.mu);
        if (g.shortcuts.find(id) != g.shortcuts.end()) {
            return KOVA_SHELL_ERR_SHORTCUT_CONFLICT;
        }
        for (const auto& [existing_id, entry] : g.shortcuts) {
            (void)existing_id;
            if (entry.key_code == key_code && entry.mods == mods) {
                return KOVA_SHELL_ERR_SHORTCUT_CONFLICT;
            }
        }
        HWND hwnd = ensure_hotkey_hwnd_locked(g);
        if (hwnd == nullptr) {
            return KOVA_SHELL_ERR_OS_FAILURE;
        }
        const int win_id = allocate_win_hotkey_id_locked(g);
        if (win_id == 0) {
            return KOVA_SHELL_ERR_OS_FAILURE;
        }
        if (!RegisterHotKey(hwnd, win_id, to_win32_mods(mods), static_cast<UINT>(key_code))) {
            const DWORD err = GetLastError();
            return err == ERROR_HOTKEY_ALREADY_REGISTERED
                ? KOVA_SHELL_ERR_SHORTCUT_CONFLICT
                : KOVA_SHELL_ERR_OS_FAILURE;
        }
        try {
            g.shortcuts.emplace(id, WinHotKeyEntry{id, key_code, mods, win_id});
            g.win_to_user.emplace(win_id, id);
        } catch (...) {
            g.shortcuts.erase(id);
            g.win_to_user.erase(win_id);
            UnregisterHotKey(hwnd, win_id);
            return KOVA_SHELL_ERR_OS_FAILURE;
        }
        return KOVA_SHELL_OK;
#else
        (void)mods;
        return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_unregister_shortcut(uint64_t id) {
    try {
#ifdef _WIN32
        auto& g = globals();
        std::lock_guard<std::mutex> lock(g.mu);
        const auto it = g.shortcuts.find(id);
        if (it == g.shortcuts.end()) {
            return KOVA_SHELL_ERR_NOT_FOUND;
        }
        if (g.hotkey_hwnd != nullptr) {
            UnregisterHotKey(g.hotkey_hwnd, it->second.win_id);
        }
        g.win_to_user.erase(it->second.win_id);
        g.shortcuts.erase(it);
        return KOVA_SHELL_OK;
#else
        (void)id;
        return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

int32_t kova_desktop_shell_poll_triggered_shortcut(uint64_t* out_id) {
    try {
        if (out_id == nullptr) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
#ifdef _WIN32
        auto& g = globals();
        std::lock_guard<std::mutex> lock(g.mu);
        if (g.hotkey_hwnd != nullptr) {
            MSG msg{};
            // Drain pending WM_HOTKEY directly without DispatchMessageW to avoid re-entering WndProc under g.mu.
            while (PeekMessageW(&msg, g.hotkey_hwnd, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
                const int win_id = static_cast<int>(msg.wParam);
                const auto it = g.win_to_user.find(win_id);
                if (it != g.win_to_user.end()) {
                    push_triggered_id_locked(g, it->second);
                }
            }
        }
        if (g.triggered_ids.empty()) {
            return 0;
        }
        *out_id = g.triggered_ids.front();
        g.triggered_ids.pop_front();
        return 1;
#else
        return 0;
#endif
    } catch (...) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
}

size_t kova_desktop_shell_enumerate_displays(
    kova_display_metrics_c_t* out_displays,
    size_t capacity) {
    try {
#ifdef _WIN32
        EnumDisplaysCtx ctx{};
        EnumDisplayMonitors(nullptr, nullptr, &enum_monitors_proc, reinterpret_cast<LPARAM>(&ctx));
        const std::vector<kova_display_metrics_c_t> normalized = normalize_win32_displays(ctx.raw);
        const size_t total = normalized.size();
        if (out_displays != nullptr && capacity > 0) {
            const size_t count = std::min(total, capacity);
            for (size_t i = 0; i < count; ++i) {
                out_displays[i] = normalized[i];
            }
        }
        return total;
#else
        (void)out_displays;
        (void)capacity;
        return 0;
#endif
    } catch (...) {
        return 0;
    }
}

uint32_t kova_desktop_shell_get_appearance(void) {
    try {
#ifdef _WIN32
        return query_win32_appearance();
#else
        return KOVA_APPEARANCE_LIGHT;
#endif
    } catch (...) {
        return KOVA_APPEARANCE_LIGHT;
    }
}

void kova_desktop_shell_stop_appearance_watch(void);

int32_t kova_desktop_shell_start_appearance_watch(kova_appearance_callback_t cb, void* user_data) {
    try {
        if (cb == nullptr) return KOVA_SHELL_ERR_INVALID_ARG;
#ifdef _WIN32
        auto& g = globals();
        std::unique_lock<std::mutex> lock(g.watch_mu);
        while (g.watch_thread.joinable()) {
            auto old_ev = std::move(g.stop_event);
            g.appearance_cb = nullptr; g.appearance_user_data = nullptr;
            if (old_ev) SetEvent(static_cast<HANDLE>(old_ev.get()));
            std::thread to_join = std::move(g.watch_thread);
            lock.unlock();
            if (to_join.get_id() == std::this_thread::get_id()) to_join.detach(); else to_join.join();
            old_ev.reset();
            lock.lock();
        }
        HANDLE raw_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (raw_ev == nullptr) return KOVA_SHELL_ERR_OS_FAILURE;
        std::shared_ptr<void> stop_ev(raw_ev, [](void* p) { CloseHandle(static_cast<HANDLE>(p)); });
        g.appearance_cb = cb; g.appearance_user_data = user_data; g.stop_event = stop_ev;
        g.last_appearance.store(query_win32_appearance(), std::memory_order_release);
        try {
            g.watch_thread = std::thread(&appearance_watch_loop, stop_ev);
        } catch (...) {
            g.appearance_cb = nullptr; g.appearance_user_data = nullptr; g.stop_event.reset();
            return KOVA_SHELL_ERR_OS_FAILURE;
        }
        return KOVA_SHELL_OK;
#else
        (void)user_data; return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
    } catch (...) { return KOVA_SHELL_ERR_OS_FAILURE; }
}

void kova_desktop_shell_stop_appearance_watch(void) {
    try {
#ifdef _WIN32
        auto& g = globals();
        std::shared_ptr<void> stop_ev;
        std::thread to_join;
        {
            std::lock_guard<std::mutex> lock(g.watch_mu);
            stop_ev = std::move(g.stop_event);
            g.appearance_cb = nullptr; g.appearance_user_data = nullptr;
            if (stop_ev) SetEvent(static_cast<HANDLE>(stop_ev.get()));
            to_join = std::move(g.watch_thread);
        }
        if (to_join.joinable()) {
            if (to_join.get_id() == std::this_thread::get_id()) to_join.detach(); else to_join.join();
        }
#endif
    } catch (...) {}
}

} // extern "C"
