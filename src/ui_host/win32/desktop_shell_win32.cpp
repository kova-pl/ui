// Windows Desktop OS Shell integration (KOV-1780):
// ShellExecuteW open_url, SHOpenFolderAndSelectItems reveal,
// RegisterHotKey/UnregisterHotKey, EnumDisplayMonitors + GetDpiForMonitor,
// and AppsUseLightTheme registry watch.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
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

typedef void (*kova_appearance_callback_t)(uint32_t appearance, void* user_data);

} // extern "C"

namespace {

constexpr size_t kMaxShellInputBytes = 4096;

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
    if (colon == std::string_view::npos || colon == 0) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    std::string scheme;
    scheme.reserve(colon);
    for (size_t i = 0; i < colon; ++i) {
        scheme.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(url[i]))));
    }
    if (scheme == "https" || scheme == "http") {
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
    if (scheme == "mailto") {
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
    // Windows paths legitimately use backslashes; reject control chars and shell metachars.
    for (unsigned char c : path) {
        if (c < 0x20 || c == 0x7f) {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
        if (c == '`' || c == '$' || c == ';' || c == '|' || c == '<' ||
            c == '>' || c == '"' || c == '\'') {
            return KOVA_SHELL_ERR_INVALID_ARG;
        }
    }
    return KOVA_SHELL_OK;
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
    int next_win_id = 1;

    std::mutex watch_mu;
    kova_appearance_callback_t appearance_cb = nullptr;
    void* appearance_user_data = nullptr;
    HANDLE stop_event = nullptr;
    std::thread watch_thread;
    std::atomic<uint32_t> last_appearance{KOVA_APPEARANCE_LIGHT};
};

WinShellGlobals& globals() {
    static WinShellGlobals* g = new WinShellGlobals();
    return *g;
}

uint32_t query_win32_appearance() {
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
    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    if (shcore == nullptr) {
        shcore = LoadLibraryW(L"shcore.dll");
    }
    if (shcore != nullptr) {
        auto fn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
        if (fn != nullptr) {
            UINT dpi_x = 96;
            UINT dpi_y = 96;
            // MDT_EFFECTIVE_DPI == 0
            if (SUCCEEDED(fn(monitor, 0, &dpi_x, &dpi_y)) && dpi_x > 0) {
                return static_cast<float>(dpi_x) / 96.0f;
            }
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
    std::vector<kova_display_metrics_c_t> list;
};

BOOL CALLBACK enum_monitors_proc(HMONITOR mon, HDC, LPRECT, LPARAM lparam) {
    auto* ctx = reinterpret_cast<EnumDisplaysCtx*>(lparam);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return TRUE;
    }
    const float scale = query_monitor_scale(mon);
    const RECT& r = mi.rcMonitor;
    const RECT& w = mi.rcWork;
    ctx->list.push_back(kova_display_metrics_c_t{
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon)),
        static_cast<float>(r.left),
        static_cast<float>(r.top),
        static_cast<float>(r.right - r.left),
        static_cast<float>(r.bottom - r.top),
        static_cast<float>(w.left),
        static_cast<float>(w.top),
        static_cast<float>(w.right - w.left),
        static_cast<float>(w.bottom - w.top),
        scale,
        static_cast<uint32_t>((mi.dwFlags & MONITORINFOF_PRIMARY) != 0 ? 1 : 0),
        0u,
    });
    return TRUE;
}

void appearance_watch_loop(HANDLE stop_event) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            0,
            KEY_NOTIFY | KEY_QUERY_VALUE,
            &key) != ERROR_SUCCESS) {
        return;
    }
    HANDLE reg_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (reg_event == nullptr) {
        RegCloseKey(key);
        return;
    }
    HANDLE handles[2] = {stop_event, reg_event};
    auto& g = globals();
    for (;;) {
        if (RegNotifyChangeKeyValue(
                key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, reg_event, TRUE) != ERROR_SUCCESS) {
            break;
        }
        const DWORD wait_res = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait_res != WAIT_OBJECT_0 + 1) {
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
    CloseHandle(reg_event);
    RegCloseKey(key);
}

#endif // _WIN32

} // namespace

extern "C" {

int32_t kova_desktop_shell_validate_url(const char* url_utf8, size_t url_len) {
    if (url_utf8 == nullptr) {
        return KOVA_SHELL_ERR_DISALLOWED_URL;
    }
    return validate_url_impl(std::string_view(url_utf8, url_len));
}

int32_t kova_desktop_shell_open_url(const char* url_utf8, size_t url_len) {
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
}

int32_t kova_desktop_shell_reveal_in_file_manager(const char* path_utf8, size_t path_len) {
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
}

int32_t kova_desktop_shell_register_shortcut(uint64_t id, uint32_t key_code, uint8_t mods) {
    if (id == 0 || key_code == 0) {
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
    const int win_id = g.next_win_id++;
    if (!RegisterHotKey(nullptr, win_id, to_win32_mods(mods), static_cast<UINT>(key_code))) {
        const DWORD err = GetLastError();
        return err == ERROR_HOTKEY_ALREADY_REGISTERED
            ? KOVA_SHELL_ERR_SHORTCUT_CONFLICT
            : KOVA_SHELL_ERR_OS_FAILURE;
    }
    g.shortcuts.emplace(id, WinHotKeyEntry{id, key_code, mods, win_id});
    g.win_to_user.emplace(win_id, id);
    return KOVA_SHELL_OK;
#else
    (void)mods;
    return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
}

int32_t kova_desktop_shell_unregister_shortcut(uint64_t id) {
#ifdef _WIN32
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    const auto it = g.shortcuts.find(id);
    if (it == g.shortcuts.end()) {
        return KOVA_SHELL_ERR_NOT_FOUND;
    }
    UnregisterHotKey(nullptr, it->second.win_id);
    g.win_to_user.erase(it->second.win_id);
    g.shortcuts.erase(it);
    return KOVA_SHELL_OK;
#else
    (void)id;
    return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
}

int32_t kova_desktop_shell_poll_triggered_shortcut(uint64_t* out_id) {
    if (out_id == nullptr) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
#ifdef _WIN32
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.mu);
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
        const int win_id = static_cast<int>(msg.wParam);
        const auto it = g.win_to_user.find(win_id);
        if (it != g.win_to_user.end()) {
            g.triggered_ids.push_back(it->second);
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
}

size_t kova_desktop_shell_enumerate_displays(
    kova_display_metrics_c_t* out_displays,
    size_t capacity) {
#ifdef _WIN32
    EnumDisplaysCtx ctx{};
    EnumDisplayMonitors(nullptr, nullptr, &enum_monitors_proc, reinterpret_cast<LPARAM>(&ctx));
    const size_t total = ctx.list.size();
    if (out_displays != nullptr && capacity > 0) {
        const size_t count = std::min(total, capacity);
        for (size_t i = 0; i < count; ++i) {
            out_displays[i] = ctx.list[i];
        }
    }
    return total;
#else
    (void)out_displays;
    (void)capacity;
    return 0;
#endif
}

uint32_t kova_desktop_shell_get_appearance(void) {
#ifdef _WIN32
    return query_win32_appearance();
#else
    return KOVA_APPEARANCE_LIGHT;
#endif
}

int32_t kova_desktop_shell_start_appearance_watch(
    kova_appearance_callback_t cb,
    void* user_data) {
    if (cb == nullptr) {
        return KOVA_SHELL_ERR_INVALID_ARG;
    }
#ifdef _WIN32
    kova_desktop_shell_stop_appearance_watch();
    auto& g = globals();
    std::lock_guard<std::mutex> lock(g.watch_mu);
    HANDLE stop_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_ev == nullptr) {
        return KOVA_SHELL_ERR_OS_FAILURE;
    }
    g.appearance_cb = cb;
    g.appearance_user_data = user_data;
    g.stop_event = stop_ev;
    g.last_appearance.store(query_win32_appearance(), std::memory_order_release);
    g.watch_thread = std::thread(&appearance_watch_loop, stop_ev);
    return KOVA_SHELL_OK;
#else
    (void)user_data;
    return KOVA_SHELL_ERR_UNSUPPORTED;
#endif
}

void kova_desktop_shell_stop_appearance_watch(void) {
#ifdef _WIN32
    auto& g = globals();
    HANDLE stop_ev = nullptr;
    std::thread to_join;
    {
        std::lock_guard<std::mutex> lock(g.watch_mu);
        stop_ev = g.stop_event;
        g.stop_event = nullptr;
        g.appearance_cb = nullptr;
        g.appearance_user_data = nullptr;
        if (stop_ev != nullptr) {
            SetEvent(stop_ev);
        }
        to_join = std::move(g.watch_thread);
    }
    if (to_join.joinable()) {
        to_join.join();
    }
    if (stop_ev != nullptr) {
        CloseHandle(stop_ev);
    }
#endif
}

} // extern "C"
