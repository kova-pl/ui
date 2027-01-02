#include "kova/pal/kova_window_shell.h"
#include <cstdio>
#include <fstream>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>
#ifdef __APPLE__
#include <cstdlib>
#include <iterator>
#include <memory>
#include <sstream>
#include <unistd.h>
#endif
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
IDataObject* shell_file_data(const uint8_t*, size_t);
#include <string>
// Internal C++ probes, not part of the public ABI.
unsigned shell_present_count(kova_win_shell_t*);
COLORREF shell_gpu_pixel(kova_win_shell_t*, UINT, UINT);
void shell_force_software(kova_win_shell_t*);
size_t shell_ime_cursor_utf8(const wchar_t*, size_t, long);
#endif

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

#ifdef _WIN32
// Run in a separate process and station so a real EmptyClipboard cannot
// replace the interactive user's clipboard, even if an assertion fails.
static int test_clipboard() {
    auto station = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
    CHECK(station && SetProcessWindowStation(station));
    auto desktop = CreateDesktopW(L"ClipboardTest", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    CHECK(desktop && SetThreadDesktop(desktop));
    const char* parts[] = {"\xe6\x96\x87", "<b>\xe6\x96\x87</b>", "a,\xe6\x96\x87\r\n"};
    CHECK(kova_win_clipboard_set_rich(parts[0],strlen(parts[0]),parts[1],strlen(parts[1]),parts[2],strlen(parts[2])));
    CHECK(OpenClipboard(nullptr));
    auto html = GetClipboardData(RegisterClipboardFormatW(L"HTML Format"));
    CHECK(html);
    auto raw = static_cast<const char*>(GlobalLock(html));
    size_t a,b,c,d;
    CHECK(raw && sscanf_s(raw,"Version:0.9\r\nStartHTML:%zu\r\nEndHTML:%zu\r\nStartFragment:%zu\r\nEndFragment:%zu",
                          &a,&b,&c,&d)==4);
    CHECK(a<c && c<d && d<b && b==strlen(raw) && !strncmp(raw+a,"<html>",6));
    CHECK(std::string(raw+c,d-c)==parts[1]);
    GlobalUnlock(html);
    CloseClipboard();
    for (int i=0; i<3; ++i) {
        size_t len;
        CHECK(kova_win_clipboard_get_format(i,nullptr,0,&len) && len==strlen(parts[i]));
        std::vector<char> buf(len);
        CHECK(!kova_win_clipboard_get_format(i,buf.data(),len-1,&len) && !buf[0]);
        CHECK(kova_win_clipboard_get_format(i,buf.data(),len,&len) && !memcmp(buf.data(),parts[i],len));
    }
    const uint8_t paths[] = "C:\\a b.txt\0D:\\\xe6\x96\x87.txt";
    using Microsoft::WRL::ComPtr;
    ComPtr<IDataObject> data;
    data.Attach(shell_file_data(paths, sizeof(paths)));
    CHECK(data);
    ComPtr<IDropSource> source;
    CHECK(SUCCEEDED(data.As(&source)));
    CHECK(source->QueryContinueDrag(TRUE, MK_LBUTTON) == DRAGDROP_S_CANCEL);
    CHECK(source->QueryContinueDrag(FALSE, MK_LBUTTON) == S_OK);
    CHECK(source->QueryContinueDrag(FALSE, 0) == DRAGDROP_S_DROP);
    ComPtr<IEnumFORMATETC> formats;
    CHECK(data->EnumFormatEtc(DATADIR_GET, &formats) == S_OK);
    FORMATETC format{};
    CHECK(formats->Next(1, &format, nullptr) == S_OK && format.cfFormat == CF_HDROP);
    CHECK(data->QueryGetData(&format) == S_OK);
    for (int i = 0; i < 2; ++i) {
        STGMEDIUM medium{};
        CHECK(data->GetData(&format, &medium) == S_OK && medium.tymed == TYMED_HGLOBAL);
        auto drop = static_cast<HDROP>(medium.hGlobal);
        CHECK(DragQueryFileW(drop, UINT_MAX, nullptr, 0) == 2);
        wchar_t path[32]{};
        CHECK(DragQueryFileW(drop, 1, path, 32) && !wcscmp(path, L"D:\\\u6587.txt"));
        ReleaseStgMedium(&medium);
    }
    format.tymed = TYMED_ISTREAM;
    CHECK(data->QueryGetData(&format) == DV_E_TYMED);
    for (bool cut : {false, true}) {
        CHECK(kova_win_clipboard_set_files(paths, sizeof(paths)-1, cut));
        CHECK(IsClipboardFormatAvailable(CF_HDROP));
        CHECK(IsClipboardFormatAvailable(RegisterClipboardFormatW(L"Preferred DropEffect")));
        bool actual = !cut;
        CHECK(kova_win_clipboard_get_files(nullptr, 0, &actual) == sizeof(paths) && actual == cut);
        uint8_t buf[sizeof(paths)]{};
        CHECK(kova_win_clipboard_get_files(buf, sizeof(buf)-1, nullptr) == sizeof(paths) && !buf[0]);
        CHECK(kova_win_clipboard_get_files(buf, sizeof(buf), &actual) == sizeof(paths));
        CHECK(!memcmp(buf, paths, sizeof(paths)) && actual == cut);
    }
    CHECK(!kova_win_clipboard_set_files(nullptr, 0, false));
    CHECK(kova_win_clipboard_get_files(nullptr, 0, nullptr) == sizeof(paths));
    return 0;
}

static int test_backdrop_alpha_mode_toggle() {
    constexpr uint32_t w = 160, h = 96;
    const uint8_t title[] = "Kova Backdrop Test";
    auto win = kova_win_create(title, sizeof(title)-1, w, h);
    CHECK(win);
    std::vector<uint8_t> buf(size_t(w) * h * 4);
    auto fill_rows = [&](uint32_t y0, uint32_t y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t i = (size_t(y) * w + x) * 4;
                buf[i] = r; buf[i+1] = g; buf[i+2] = b; buf[i+3] = a;
            }
        }
    };
    const uint32_t modes[] = {
        KOVA_WIN_BACKDROP_NONE,
        KOVA_WIN_BACKDROP_MICA,
        KOVA_WIN_BACKDROP_ACRYLIC,
        KOVA_WIN_BACKDROP_MICA_ALT,
        KOVA_WIN_BACKDROP_NONE,
    };
    for (uint32_t mode : modes) {
        const bool is_translucent = mode != KOVA_WIN_BACKDROP_NONE;
        kova_win_set_appearance(win, true, mode);
        fill_rows(0, h, 32, 64, 128, 0xcc);
        CHECK(kova_win_present_subrect_dirty(win, buf.data(), w, h, 0, 0, w, h, 0, h));
        if (shell_present_count(win)) {
            const COLORREF expected_full = is_translucent ? RGB(26, 51, 102) : RGB(32, 64, 128);
            CHECK(shell_gpu_pixel(win, 16, 20) == expected_full);
        }
        // Dirty-band partial present overwrites cleanly (PRIMITIVE_BLEND_COPY, zero alpha creep).
        fill_rows(16, 48, 0, 255, 0, 0x80);
        CHECK(kova_win_present_subrect_dirty(win, buf.data(), w, h, 0, 0, w, h, 16, 48));
        CHECK(kova_win_present_subrect_dirty(win, buf.data(), w, h, 0, 0, w, h, 16, 48));
        if (shell_present_count(win)) {
            const COLORREF expected_full = is_translucent ? RGB(26, 51, 102) : RGB(32, 64, 128);
            const COLORREF expected_band = is_translucent ? RGB(0, 128, 0) : RGB(0, 255, 0);
            CHECK(shell_gpu_pixel(win, 16, 8) == expected_full);
            CHECK(shell_gpu_pixel(win, 16, 24) == expected_band);
        }
    }
    kova_win_destroy(win);
    return 0;
}
#endif

#ifdef __APPLE__
static bool has_ffmpeg() {
    if (access("/opt/homebrew/bin/ffmpeg", X_OK) == 0) return true;
    const char* path = std::getenv("PATH");
    std::istringstream dirs(path ? path : "");
    for (std::string dir; std::getline(dirs, dir, ':'); )
        if (access(((dir.empty() ? "." : dir) + "/ffmpeg").c_str(), X_OK) == 0) return true;
    return false;
}

static int test_macos_playback() {
    char dir[] = "/tmp/kova-shell.XXXXXX";
    CHECK(mkdtemp(dir));
    struct Capture {
        std::string root, script, movie;
        ~Capture() {
            unsetenv("KOVA_WIN_E2E_SCRIPT");
            unsetenv("KOVA_WIN_RECORD_MP4");
            unsetenv("KOVA_WIN_RECORD_FPS");
            unsetenv("KOVA_WIN_RECORD_CURSOR");
            unlink(script.c_str());
            unlink(movie.c_str());
            rmdir(root.c_str());
        }
    } files{dir, std::string(dir) + "/input", std::string(dir) + "/test video.mp4"};
    std::ofstream script(files.script);
    script << "  # top-left logical coordinates\r\n\n"
              " move 0 120 4 6 0.5 0.25\r\n"
              "click 150 12 14\n"
              "click 280 0.25 0.5 right\n"
              "wheel 400 560 25 30 -17 41\n"
              "key 580 Page_Up CmD+Shift,OPT\n"
              "key 590 / control\n"
              "key 600 F12\n"
              "text 610 12\tA  é文😀\r\n"
              "text 700 0 ok\n"
              "close 760\n";
    script.close();
    CHECK(script.good());
    CHECK(!setenv("KOVA_WIN_E2E_SCRIPT", files.script.c_str(), 1));
    CHECK(!setenv("KOVA_WIN_RECORD_MP4", files.movie.c_str(), 1));
    CHECK(!setenv("KOVA_WIN_RECORD_FPS", "30", 1));
    CHECK(!setenv("KOVA_WIN_RECORD_CURSOR", "1", 1));
    std::unique_ptr<kova_win_shell_t, decltype(&kova_win_destroy)> window(
        kova_win_create(nullptr, 0, 320, 200), kova_win_destroy);
    auto* win = window.get();
    uint32_t w, h;
    float scale;
    CHECK(win && kova_win_poll_resize(win, &w, &h, &scale) && scale > 0);
    std::vector<uint8_t> pixels(w * h * 4, 255);
    const uint64_t start = kova_win_monotonic_ms();
    CHECK(kova_win_present_rgba(win, pixels.data(), w, h));
    bool closed = false, endpoint = false, moved = false;
    unsigned buttons = 0, keys = 0, chars = 0, presented = 0;
    int dx = 0, dy = 0;
    const char* expected[] = {"A", " ", " ", "é", "文", "😀", "o", "k"};
    while (!closed && kova_win_monotonic_ms() - start < 4000) {
        kova_win_wait_events(win, 100);
        kova_win_event_c_t e{};
        while (kova_win_poll_event(win, &e)) {
            const bool right = buttons >= 2;
            const bool at_click = e.mouse_x == (right ? w / scale / 4 : 12) &&
                                  e.mouse_y == (right ? h / scale / 2 : 14);
            switch (e.kind) {
            case KOVA_WIN_EV_MOUSE_MOVE:
                if (e.mouse_x == w / scale / 2 && e.mouse_y == h / scale / 4) {
                    CHECK(!buttons);
                    endpoint = true;
                }
                if (at_click) moved = true;
                break;
            case KOVA_WIN_EV_MOUSE_DOWN:
            case KOVA_WIN_EV_MOUSE_UP:
                CHECK(endpoint && moved && at_click && buttons < 4);
                CHECK(e.kind == (buttons % 2 ? KOVA_WIN_EV_MOUSE_UP : KOVA_WIN_EV_MOUSE_DOWN));
                CHECK(e.mouse_button == (right ? KOVA_WIN_MOUSE_RIGHT : KOVA_WIN_MOUSE_LEFT));
                CHECK(e.click_count == 1);
                if (++buttons % 2 == 0) moved = false;
                break;
            case KOVA_WIN_EV_WHEEL:
                CHECK(buttons == 4 && keys == 0 && e.mouse_x == 25 && e.mouse_y == 30);
                CHECK(e.delta_x <= 0 && e.delta_y >= 0);
                dx += e.delta_x;
                dy += e.delta_y;
                break;
            case KOVA_WIN_EV_KEYDOWN:
                CHECK(dx == -17 && dy == 41 && keys < 3);
                if (keys == 0) {
                    CHECK(e.key_code == KOVA_WIN_VKEY_PAGE_UP);
                    CHECK(e.mods == (KOVA_WIN_MOD_SUPER | KOVA_WIN_MOD_SHIFT | KOVA_WIN_MOD_ALT));
                } else if (keys == 1) {
                    CHECK(e.key_code == '/' && e.mods == KOVA_WIN_MOD_CTRL);
                } else {
                    CHECK(e.key_code == KOVA_WIN_VKEY_F12 && !e.mods);
                }
                ++keys;
                break;
            case KOVA_WIN_EV_TEXT:
                CHECK(keys == 3 && chars < std::size(expected));
                CHECK(e.utf8_len == strlen(expected[chars]));
                CHECK(!memcmp(e.utf8_bytes, expected[chars], e.utf8_len));
                ++chars;
                break;
            case KOVA_WIN_EV_CLOSE:
                CHECK(!closed && chars == std::size(expected));
                CHECK(kova_win_monotonic_ms() - start >= 760);
                closed = true;
                break;
            }
        }
        const auto elapsed = kova_win_monotonic_ms() - start;
        for (size_t i = 0; i < pixels.size(); i += 4) pixels[i] = uint8_t(elapsed);
        // Exercise nonzero source offsets, a smaller capture, then a return to full size.
        if (elapsed >= 300 && elapsed < 450)
            presented += kova_win_present_subrect_dirty(win, pixels.data(), w, h, 5, 7, w-10, h-14, 8, 12);
        else
            presented += kova_win_present_rgba(win, pixels.data(), w, h);
    }
    CHECK(closed && presented);
    window.reset();
    if (has_ffmpeg()) {
        std::ifstream mp4(files.movie, std::ios::binary);
        char header[12];
        CHECK(mp4.read(header, sizeof(header)) && !memcmp(header + 4, "ftyp", 4));
    }
    return 0;
}
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    if (argc == 2 && !strcmp(argv[1], "--clipboard")) return test_clipboard();
#endif
    static_assert(sizeof(kova_win_event_c_t) == 152);
    static_assert(KOVA_WIN_EV_THEME_CHANGE == 13);
    static_assert(KOVA_WIN_EV_TRAY_CLICK == 14);
    static_assert(KOVA_WIN_EV_TRAY_RCLICK == 15);
    static_assert(KOVA_WIN_EV_TRAY_DBLCLICK == 16);
    static_assert(KOVA_WIN_POPUP_BORDERLESS == 4u);
    static_assert(KOVA_WIN_POPUP_TOOLWINDOW == 8u);
    static_assert(KOVA_WIN_POPUP_START_HIDDEN == 16u);
    static_assert(KOVA_WIN_POPUP_FLYOUT == (KOVA_WIN_POPUP_BORDERLESS | KOVA_WIN_POPUP_TOOLWINDOW | KOVA_WIN_POPUP_TOPMOST));
    uint8_t a[] = {1, 2, 3, 4, 0, 5, 6, 7, 8};
    kova_win_rgba_to_bgra_rows(a, 5, a, 5, 1, 2);
    CHECK(a[0] == 3 && a[2] == 1 && a[4] == 0 && a[5] == 7 && a[8] == 8);
    auto before = kova_win_monotonic_ns();
    kova_win_sleep_ms(2);
    CHECK(kova_win_monotonic_ns() > before);
    CHECK(!kova_win_create(nullptr, 0, 0, 1));
    CHECK(!kova_win_wake(nullptr));
    CHECK(!kova_win_has_events(nullptr));
    kova_win_focus(nullptr);
    kova_win_set_topmost(nullptr, true);
    kova_win_set_visible(nullptr, false);
    CHECK(!kova_win_is_visible(nullptr));
    kova_win_set_pos(nullptr, 10, 20);
    CHECK(!kova_win_tray_create(nullptr, nullptr, 0, nullptr, 0, 0));
    CHECK(!kova_win_tray_set_tooltip(nullptr, nullptr, 0));
    CHECK(!kova_win_tray_set_icon_rgba(nullptr, nullptr, 0, 0));
    CHECK(!kova_win_tray_get_anchor_rect(nullptr, nullptr, nullptr, nullptr, nullptr));
    kova_win_tray_destroy(nullptr);
    constexpr uint32_t w = 320, h = 200;
    std::vector<uint8_t> fb(w*h*4, 255);
    for (size_t i = 0; i < fb.size(); i += 4) fb[i+1] = fb[i+2] = 0;
    const uint8_t file[] = "shell-frame.png";
    CHECK(kova_win_save_png_rgba(fb.data(), w, h, file, sizeof(file)-1));
    std::ifstream f("shell-frame.png", std::ios::binary);
    uint8_t sig[8];
    CHECK(f.read(reinterpret_cast<char*>(sig), 8) && !std::memcmp(sig, "\211PNG\r\n\032\n", 8));
    f.close();
#if defined(_WIN32) || defined(__APPLE__) || defined(KOVA_UI_HAS_GTK4_WINDOW_SHELL)
#if defined(KOVA_UI_HAS_GTK4_WINDOW_SHELL)
    if (!kova_win_supported()) {
        CHECK(!kova_win_create(nullptr, 0, w, h));
        return 0;
    }
#endif
    CHECK(kova_win_supported());
    auto s = kova_win_create(nullptr, 0, w, h);
    CHECK(s);
    const auto hz = kova_win_refresh_rate_hz(s);
    const auto accent = kova_win_system_accent_rgba();
    const bool dark = kova_win_system_dark_mode(), reduced = kova_win_system_reduced_motion();
    CHECK(hz >= 30 && kova_win_refresh_rate_hz(nullptr) == 60);
    CHECK((accent & 255) == 255 && !kova_win_wait_vblank(nullptr));
    CHECK(dark == kova_win_system_dark_mode() && reduced == kova_win_system_reduced_motion());
    std::printf("dark=%d reduced=%d accent=%08x hz=%u wait=%d\n",
                dark, reduced, accent, hz, kova_win_wait_vblank(s));
    const uint8_t title[] = "Kova Window Shell Test";
    kova_win_set_title(s, title, sizeof(title)-1);
    uint32_t cw = 0, ch = 0;
    float scale = 0;
    CHECK(kova_win_poll_resize(s, &cw, &ch, &scale) && cw && ch && scale > 0);
    CHECK(!kova_win_poll_resize(s, nullptr, nullptr, nullptr));
    CHECK(kova_win_present_rgba(s, fb.data(), w, h));
    kova_win_wait_events(s, 0);
    CHECK(!kova_win_present_subrect_dirty(s, fb.data(), w, h, UINT32_MAX, 1, 2, 2, 1, 3));
    kova_win_set_ime_caret_rect(s, 1, 2, 3, 16);
    kova_win_event_c_t queued{};
    kova_win_wait_events(s, 0);
    while (kova_win_poll_event(s, &queued)) {}
    std::atomic<bool> waking{false};
    bool posted = false;
    uint64_t sent = 0;
    std::thread worker([&] {
        kova_win_sleep_ms(30);
        sent = kova_win_monotonic_ns();
        waking.store(true);
        posted = kova_win_wake(s);
    });
    auto started = kova_win_monotonic_ns();
    bool woke;
    do {
        woke = kova_win_wait_events(s, 5000);
        while (kova_win_poll_event(s, &queued)) {}
    } while (!waking.load() && kova_win_monotonic_ns()-started < 200000000);
    auto stopped = kova_win_monotonic_ns();
    worker.join();
    std::printf("wait %.3f ms, wake latency %.3f ms\n", (stopped-started)/1e6, (stopped-sent)/1e6);
    CHECK(posted && woke && stopped >= sent && stopped-started < 200000000);
#ifdef _WIN32
    HWND hwnd = FindWindowW(L"Kova.WindowShell", L"Kova Window Shell Test");
    CHECK(hwnd && IsWindowVisible(hwnd) && cw == w && ch == h);
    CHECK(!kova_win_uses_kova_ui_host());
    BOOL animate;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0)) CHECK(reduced == !animate);
    while (kova_win_poll_event(s, &queued)) {}
    SendMessageW(hwnd, WM_SETTINGCHANGE, 0, 0);
    CHECK(!kova_win_poll_event(s, &queued));
    SendMessageW(hwnd, WM_SETTINGCHANGE, 0, LPARAM(L"ImmersiveColorSet"));
    SendMessageW(hwnd, WM_MOUSEMOVE, 0, 0);
    SendMessageW(hwnd, WM_DWMCOLORIZATIONCOLORCHANGED, 0, 0);
    CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_THEME_CHANGE);
    CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_MOUSE_MOVE);
    CHECK(!kova_win_poll_event(s, &queued));
    for (auto action : {SPI_GETCLIENTAREAANIMATION, SPI_SETCLIENTAREAANIMATION, SPI_SETHIGHCONTRAST, 0}) {
        SendMessageW(hwnd, action ? WM_SETTINGCHANGE : WM_DWMCOLORIZATIONCOLORCHANGED, action, 0);
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_THEME_CHANGE);
    }
    CHECK(!kova_win_begin_file_drag(s, nullptr, 0, false));
    const int ids[] = {32512, 32649, 32513, 32644, 32645, 32646, 32648};
    for (unsigned i = 0; i < std::size(ids); ++i) {
        kova_win_set_cursor(s, i);
        CHECK(SendMessageW(hwnd, WM_SETCURSOR, WPARAM(hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE)));
        CHECK(GetCursor() == LoadCursorW(nullptr, MAKEINTRESOURCEW(ids[i])));
    }
    kova_win_set_cursor(s, KOVA_WIN_CURSOR_DEFAULT);
    while (kova_win_poll_event(s, &queued)) {}
    for (unsigned bit = 0; bit < 16; ++bit) {
        unsigned button = 1u << bit;
        SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(3, 4));
        CHECK(SendMessageW(hwnd, WM_XBUTTONDOWN, MAKEWPARAM(0, button), 0));
        CHECK(SendMessageW(hwnd, WM_XBUTTONUP, MAKEWPARAM(0, button), 0));
        if (bit < 2) {
            auto command = bit == 0 ? APPCOMMAND_BROWSER_BACKWARD : APPCOMMAND_BROWSER_FORWARD;
            CHECK(SendMessageW(hwnd, WM_APPCOMMAND, WPARAM(hwnd), MAKELPARAM(0, FAPPCOMMAND_MOUSE | command)));
        }
        SendMessageW(hwnd, WM_MOUSELEAVE, 0, 0);
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_MOUSE_MOVE);
        unsigned expected = 3 + bit;
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_MOUSE_DOWN && queued.mouse_button == expected);
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_MOUSE_UP && queued.mouse_button == expected);
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_MOUSE_LEAVE);
    }
    static_assert(KOVA_WIN_MOUSE_LEFT == 0 && KOVA_WIN_MOUSE_RIGHT == 1 &&
                  KOVA_WIN_MOUSE_MIDDLE == 2 && KOVA_WIN_MOUSE_X1 == 3 &&
                  KOVA_WIN_MOUSE_X2 == 4 && KOVA_WIN_MOUSE_EXTRA_BASE == 5);
    static_assert(sizeof(kova_win_event_c_t) == 152);
    POINT wheelPoint{12, 18};
    CHECK(ClientToScreen(hwnd, &wheelPoint));
    for (int sign : {-1, 1}) {
        for (int i = 0; i < 2; ++i)
            SendMessageW(hwnd, WM_MOUSEHWHEEL, MAKEWPARAM(0, sign * WHEEL_DELTA / 2),
                         MAKELPARAM(wheelPoint.x, wheelPoint.y));
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_WHEEL);
        CHECK(queued.delta_x == sign && queued.delta_y == 0);
        CHECK(queued.mouse_x == 12/scale && queued.mouse_y == 18/scale);
        CHECK(!kova_win_poll_event(s, &queued));
    }
    const struct { UINT vk, command, code; } shortcuts[] = {
        {VK_BROWSER_BACK, APPCOMMAND_BROWSER_BACKWARD, KOVA_WIN_VKEY_BROWSER_BACK},
        {VK_BROWSER_FORWARD, APPCOMMAND_BROWSER_FORWARD, KOVA_WIN_VKEY_BROWSER_FORWARD},
        {VK_BROWSER_REFRESH, APPCOMMAND_BROWSER_REFRESH, KOVA_WIN_VKEY_BROWSER_REFRESH},
        {VK_BROWSER_SEARCH, APPCOMMAND_BROWSER_SEARCH, KOVA_WIN_VKEY_BROWSER_SEARCH},
        {VK_BROWSER_HOME, APPCOMMAND_BROWSER_HOME, KOVA_WIN_VKEY_BROWSER_HOME},
        {VK_MEDIA_PLAY_PAUSE, APPCOMMAND_MEDIA_PLAY_PAUSE, KOVA_WIN_VKEY_MEDIA_PLAY_PAUSE},
        {VK_MEDIA_NEXT_TRACK, APPCOMMAND_MEDIA_NEXTTRACK, KOVA_WIN_VKEY_MEDIA_NEXT_TRACK},
        {VK_MEDIA_PREV_TRACK, APPCOMMAND_MEDIA_PREVIOUSTRACK, KOVA_WIN_VKEY_MEDIA_PREV_TRACK},
    };
    unsigned code = 0x110020;
    for (auto shortcut : shortcuts) {
        CHECK(shortcut.code == code++);
        SendMessageW(hwnd, WM_KEYDOWN, shortcut.vk, 1);
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_KEYDOWN && queued.key_code == shortcut.code);
        CHECK(!kova_win_poll_event(s, &queued));
        CHECK(SendMessageW(hwnd, WM_APPCOMMAND, WPARAM(hwnd), MAKELPARAM(0, shortcut.command)));
        CHECK(kova_win_poll_event(s, &queued) && queued.kind == KOVA_WIN_EV_KEYDOWN && queued.key_code == shortcut.code);
        CHECK(!kova_win_poll_event(s, &queued));
    }
    CHECK(GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_ACCEPTFILES);
    const std::wstring second = L"D:\\" + std::wstring(140, L'x') + L".txt";
    std::wstring paths = L"C:\\\u6587.txt";
    paths.push_back(0);
    paths += second;
    paths.push_back(0);
    const size_t path_bytes = (paths.size() + 1) * sizeof(wchar_t);
    const auto drop = GlobalAlloc(GHND, sizeof(DROPFILES) + path_bytes);
    CHECK(drop);
    auto* files = static_cast<DROPFILES*>(GlobalLock(drop));
    CHECK(files);
    files->fWide = TRUE;
    files->pFiles = sizeof(DROPFILES);
    files->pt = {12, 18};
    std::memcpy(files + 1, paths.c_str(), path_bytes);
    GlobalUnlock(drop);
    SendMessageW(hwnd, WM_DROPFILES, WPARAM(drop), 0);
    unsigned drops = 0;
    kova_win_event_c_t event{};
    while (kova_win_poll_event(s, &event)) {
        if (event.kind != KOVA_WIN_EV_DROP_FILES) continue;
        CHECK(event.mouse_x == 12/scale && event.mouse_y == 18/scale);
        ++drops;
    }
    CHECK(drops == 2);
    const std::string expected_paths[] = {"C:\\\xe6\x96\x87.txt", std::string(second.begin(), second.end())};
    for (const auto& expected : expected_paths) {
        uint8_t buf[256]{};
        CHECK(kova_win_poll_dropped_file(s, nullptr, 0) == expected.size());
        CHECK(kova_win_poll_dropped_file(s, buf, 1) == expected.size() && !buf[0]);
        CHECK(kova_win_poll_dropped_file(s, buf, expected.size()) == expected.size());
        CHECK(!std::memcmp(buf, expected.data(), expected.size()));
    }
    CHECK(!kova_win_poll_dropped_file(s, nullptr, 0));
    auto presents = shell_present_count(s);
    std::printf("presentation: %s, initial flips %u\n", presents ? "DXGI" : "GDI", presents);
    auto pixel = [&](int x, int y) {
        HDC dc = GetDC(hwnd);
        HDC copy = CreateCompatibleDC(dc);
        auto bmp = CreateCompatibleBitmap(dc, w, h);
        auto old = SelectObject(copy, bmp);
        SendMessageW(hwnd, WM_PRINTCLIENT, WPARAM(copy), PRF_CLIENT);
        auto color = GetPixel(copy, x, y);
        SelectObject(copy, old);
        DeleteObject(bmp);
        DeleteDC(copy);
        ReleaseDC(hwnd, dc);
        return color;
    };
    CHECK(pixel(16, 16) == RGB(255,0,0));
    for (size_t i = 0; i < fb.size(); i += 4) { fb[i] = 0; fb[i+2] = 255; }
    CHECK(kova_win_present_rgba_dirty(s, fb.data(), w, h, 20, 40));
    if (presents) {
        CHECK(shell_present_count(s) > presents);
        CHECK(shell_gpu_pixel(s, 16, 16) == RGB(255,0,0));
        CHECK(shell_gpu_pixel(s, 16, 21) == RGB(0,0,255));
    }
    CHECK(pixel(16, 16) == RGB(255,0,0) && pixel(16, 21) == RGB(0,0,255));
    // Composition visuals bypass the HWND's GDI redirection surface.
    HDC window = GetDC(hwnd);
    HDC memory = CreateCompatibleDC(window);
    HBITMAP bitmap = CreateCompatibleBitmap(window, w, h);
    CHECK(window && memory && bitmap);
    auto previous = SelectObject(memory, bitmap);
    SendMessageW(hwnd, WM_PRINTCLIENT, WPARAM(memory), PRF_CLIENT);
    SelectObject(memory, previous);
    BITMAPINFO info{};
    info.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(w), -LONG(h), 1, 32, BI_RGB};
    std::vector<uint8_t> capture(fb.size());
    CHECK(GetDIBits(memory, bitmap, 0, h, capture.data(), &info, DIB_RGB_COLORS) == h);
    DeleteObject(bitmap);
    DeleteDC(memory);
    ReleaseDC(hwnd, window);
    kova_win_rgba_to_bgra_rows(capture.data(), w*4, capture.data(), w*4, w, h);
    for (size_t i = 3; i < capture.size(); i += 4) capture[i] = 255;
    CHECK(capture[(16*w+16)*4] == 255 && capture[(16*w+16)*4+2] == 0);
    CHECK(capture[(21*w+16)*4] == 0 && capture[(21*w+16)*4+2] == 255);
    const uint8_t snapshot[] = "shell-hwnd.png";
    CHECK(kova_win_save_png_rgba(capture.data(), w, h, snapshot, sizeof(snapshot)-1));
    fb[(10*w+10)*4+1] = 255;
    CHECK(kova_win_present_subrect_dirty(s, fb.data(), w, h, 10, 10, 100, 90, 10, 11));
    CHECK(pixel(0, 0) == RGB(0,255,255));
    InvalidateRect(hwnd, nullptr, FALSE);
    UpdateWindow(hwnd);
    CHECK(pixel(0, 0) == RGB(0,255,255));
    RECT bounds{};
    GetWindowRect(hwnd, &bounds);
    CHECK(SetWindowPos(hwnd, nullptr, 0, 0, bounds.right-bounds.left+32,
        bounds.bottom-bounds.top+16, SWP_NOMOVE | SWP_NOZORDER));
    CHECK(kova_win_poll_resize(s, &cw, &ch, &scale) && cw == w+32 && ch == h+16);
    PostMessageW(hwnd, WM_IME_STARTCOMPOSITION, 0, 0);
    PostMessageW(hwnd, WM_IME_ENDCOMPOSITION, 0, 0);
    PostMessageW(hwnd, WM_KEYDOWN, VK_LEFT, 1);
    for (UINT vk = VK_F1; vk <= VK_F12; ++vk) PostMessageW(hwnd, WM_KEYDOWN, vk, 1);
    unsigned function_keys = 0;
    PostMessageW(hwnd, WM_CHAR, 0xd83d, 1);
    PostMessageW(hwnd, WM_CHAR, 0xde00, 1);
    PostMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(9, 10));
    PostMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(11, 12));
    PostMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(11, 12));
    PostMessageW(hwnd, WM_MOUSEWHEEL, MAKEWPARAM(0,120), 0);
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    CHECK(kova_win_wait_events(s, 100));
    unsigned seen = 0;
    kova_win_event_c_t ev{};
    while (kova_win_poll_event(s, &ev)) {
        if (ev.kind == KOVA_WIN_EV_KEYDOWN && ev.key_code >= KOVA_WIN_VKEY_F1 &&
            ev.key_code <= KOVA_WIN_VKEY_F12) {
            CHECK(ev.key_code == 0x110010u + function_keys);
            ++function_keys;
        }
        if (ev.kind == KOVA_WIN_EV_KEYDOWN && ev.key_code == KOVA_WIN_VKEY_LEFT) seen |= 1;
        if (ev.kind == KOVA_WIN_EV_TEXT && ev.utf8_len == 4 && !memcmp(ev.utf8_bytes,"\xf0\x9f\x98\x80",4)) seen |= 2;
        if (ev.kind == KOVA_WIN_EV_MOUSE_DOWN) seen |= 4;
        if (ev.kind == KOVA_WIN_EV_MOUSE_MOVE) seen |= 8;
        if (ev.kind == KOVA_WIN_EV_MOUSE_UP) seen |= 16;
        if (ev.kind == KOVA_WIN_EV_WHEEL && ev.delta_y == 1) seen |= 32;
        if (ev.kind == KOVA_WIN_EV_CLOSE) seen |= 64;
        if (ev.kind == KOVA_WIN_EV_IME_PREEDIT && !ev.utf8_len) seen |= 128;
    }
    CHECK(seen == 255);
    CHECK(function_keys == 12);
    // Win32 IME / printable key double-dispatch & cursor clamp regression checks.
    while (kova_win_poll_event(s, &ev)) {}
    SendMessageW(hwnd, WM_KEYDOWN, VK_PROCESSKEY, 1);
    SendMessageW(hwnd, WM_KEYDOWN, VK_PACKET, 1);
    CHECK(!kova_win_poll_event(s, &ev));
    SendMessageW(hwnd, WM_KEYDOWN, VK_OEM_1, 1);
    SendMessageW(hwnd, WM_CHAR, L';', 1);
    CHECK(SendMessageW(hwnd, WM_IME_CHAR, L';', 1) == 0);
    unsigned semi_text = 0, semi_keydown = 0;
    while (kova_win_poll_event(s, &ev)) {
        if (ev.kind == KOVA_WIN_EV_KEYDOWN) ++semi_keydown;
        if (ev.kind == KOVA_WIN_EV_TEXT && ev.utf8_len == 1 && ev.utf8_bytes[0] == ';') ++semi_text;
    }
    CHECK(semi_keydown == 0 && semi_text == 1);
    CHECK(SendMessageW(hwnd, WM_SYSKEYDOWN, VK_LEFT, 1) == 0);
    CHECK(kova_win_poll_event(s, &ev) && ev.kind == KOVA_WIN_EV_KEYDOWN && ev.key_code == KOVA_WIN_VKEY_LEFT);
    CHECK(!kova_win_poll_event(s, &ev));
    CHECK(shell_ime_cursor_utf8(L"\u4e2d\u6587", 2, -1) == 0);
    CHECK(shell_ime_cursor_utf8(L"\u4e2d\u6587", 2, 1) == 3);
    CHECK(shell_ime_cursor_utf8(L"\u4e2d\u6587", 2, 99) == 6);
    {
        auto big = kova_win_create(nullptr, 0, 10000, 10000);
        CHECK(big);
        uint32_t bw = 0, bh = 0;
        float bs = 0;
        CHECK(kova_win_poll_resize(big, &bw, &bh, &bs));
        MONITORINFO mi{sizeof(mi)};
        CHECK(GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi));
        CHECK(LONG(bw) <= mi.rcWork.right - mi.rcWork.left && LONG(bh) <= mi.rcWork.bottom - mi.rcWork.top);
        kova_win_destroy(big);
    }
    (void)kova_win_clipboard_paste(nullptr, 0); // Never overwrite the user's clipboard.
#endif
#ifdef _WIN32
    CHECK(SendMessageW(hwnd, WM_ERASEBKGND, 0, 0) == 1);
    shell_force_software(s);
    CHECK(kova_win_present_rgba(s, fb.data(), w, h));
    HDC screen = GetDC(hwnd);
    CHECK(GetPixel(screen, 16, 1) == RGB(0,0,255));
    ReleaseDC(hwnd, screen);
#endif
    kova_win_set_appearance(s, true, KOVA_WIN_BACKDROP_MICA);
    kova_win_set_backdrop(s, KOVA_WIN_BACKDROP_NONE);
    const uint8_t generic[] = "Files";
    kova_win_sync_generic_chrome(s, cw/scale, ch/scale, false, generic, sizeof(generic)-1);
    CHECK(kova_win_host_scene_node_count(s) == unsigned(kova_win_uses_kova_ui_host()));
#ifdef _WIN32
    wchar_t caption[32]{};
    CHECK(GetWindowTextW(hwnd, caption, 32) == 5 && !wcscmp(caption, L"Files"));
#endif
    kova_win_sync_generic_chrome(s, cw/scale, ch/scale, true, generic, sizeof(generic)-1);
    CHECK(kova_win_host_scene_node_count(s) == unsigned(kova_win_uses_kova_ui_host()));
#ifdef _WIN32
    {
        const uint8_t popup_title[] = "Kova Popup Test";
        auto popup = kova_win_create_owned(s, popup_title, sizeof(popup_title)-1, 240, 160,
                                           KOVA_WIN_POPUP_OWNED | KOVA_WIN_POPUP_TOPMOST);
        CHECK(popup);
        HWND popup_hwnd = FindWindowW(L"Kova.WindowShell", L"Kova Popup Test");
        CHECK(popup_hwnd && popup_hwnd != hwnd && IsWindowVisible(popup_hwnd));
        CHECK(GetWindow(popup_hwnd, GW_OWNER) == hwnd);
        CHECK((GetWindowLongPtrW(popup_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
        RECT pr{};
        CHECK(GetWindowRect(popup_hwnd, &pr));
        MONITORINFO pmi{sizeof(pmi)};
        CHECK(GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &pmi));
        CHECK(pr.left >= pmi.rcWork.left && pr.top >= pmi.rcWork.top &&
              pr.right <= pmi.rcWork.right && pr.bottom <= pmi.rcWork.bottom);

        kova_win_set_topmost(popup, false);
        CHECK((GetWindowLongPtrW(popup_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0);
        kova_win_set_topmost(popup, true);
        CHECK((GetWindowLongPtrW(popup_hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);

        ShowWindow(popup_hwnd, SW_MINIMIZE);
        kova_win_focus(popup);
        CHECK(!IsIconic(popup_hwnd));

        kova_win_wait_events(s, 0);
        uint32_t tmp_w = 0, tmp_h = 0;
        float tmp_s = 0;
        (void)kova_win_poll_resize(s, &tmp_w, &tmp_h, &tmp_s);
        (void)kova_win_poll_resize(popup, &tmp_w, &tmp_h, &tmp_s);
        while (kova_win_poll_event(s, &ev)) {}
        while (kova_win_poll_event(popup, &ev)) {}
        CHECK(!kova_win_has_events(s));
        CHECK(!kova_win_has_events(popup));

        SendMessageW(popup_hwnd, WM_CLOSE, 0, 0);
        CHECK(kova_win_has_events(popup));
        CHECK(!kova_win_has_events(s));
        CHECK(kova_win_poll_event(popup, &ev) && ev.kind == KOVA_WIN_EV_CLOSE);
        CHECK(!kova_win_has_events(popup));
        CHECK(IsWindow(hwnd));

        kova_win_destroy(popup);
        CHECK(!IsWindow(popup_hwnd));
        CHECK(IsWindow(hwnd));
    }
    // Flyout (borderless toolwindow, start hidden) + visibility + positioning + work area + system tray.
    {
        const uint8_t flyout_title[] = "Kova Flyout Test";
        auto flyout = kova_win_create_owned(s, flyout_title, sizeof(flyout_title)-1, 320, 420,
                                            KOVA_WIN_POPUP_FLYOUT | KOVA_WIN_POPUP_START_HIDDEN);
        CHECK(flyout);
        HWND flyout_hwnd = FindWindowW(L"Kova.WindowShell.Borderless", L"Kova Flyout Test");
        CHECK(flyout_hwnd && flyout_hwnd != hwnd);
        CHECK(!kova_win_is_visible(flyout));
        const LONG_PTR fstyle = GetWindowLongPtrW(flyout_hwnd, GWL_STYLE);
        const LONG_PTR fex = GetWindowLongPtrW(flyout_hwnd, GWL_EXSTYLE);
        CHECK((fstyle & WS_POPUP) != 0);
        CHECK((fstyle & WS_CAPTION) == 0);
        CHECK((fex & WS_EX_TOOLWINDOW) != 0);
        CHECK((fex & WS_EX_TOPMOST) != 0);

        int32_t wx = 0, wy = 0, ww = 0, wh = 0;
        CHECK(kova_win_get_work_area(s, &wx, &wy, &ww, &wh));
        CHECK(ww > 0 && wh > 0);
        kova_win_set_pos(flyout, wx + 40, wy + 50);
        RECT fr{};
        CHECK(GetWindowRect(flyout_hwnd, &fr));
        CHECK(fr.left == wx + 40 && fr.top == wy + 50);
        CHECK(fr.right - fr.left == 320 && fr.bottom - fr.top == 420);

        kova_win_set_appearance(flyout, true, KOVA_WIN_BACKDROP_ACRYLIC);
        kova_win_set_visible(flyout, true);
        CHECK(kova_win_is_visible(flyout));
        while (kova_win_poll_event(flyout, &ev)) {}
        SendMessageW(flyout_hwnd, WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, 0), 0);
        CHECK(kova_win_poll_event(flyout, &ev) && ev.kind == KOVA_WIN_EV_FOCUS && ev.key_code == 0);
        kova_win_set_visible(flyout, false);
        CHECK(!kova_win_is_visible(flyout));
        kova_win_destroy(flyout);
        CHECK(!IsWindow(flyout_hwnd));

        // Tray icon creation, RGBA icon update, tooltip update, anchor rect, callback messages, cleanup.
        const uint8_t tip1[] = "Kova Tray One";
        const uint8_t tip2[] = "Kova Tray Two";
        std::vector<uint8_t> icon(16u * 16u * 4u, 0);
        for (size_t i = 0; i < icon.size(); i += 4) {
            icon[i + 0] = 56;
            icon[i + 1] = 189;
            icon[i + 2] = 248;
            icon[i + 3] = 255;
        }
        const bool tray_ok = kova_win_tray_create(s, tip1, sizeof(tip1)-1, icon.data(), 16, 16);
        // Tray icon registration can return false only in non-interactive WindowStations without Explorer.
        if (tray_ok) {
            CHECK(kova_win_tray_set_tooltip(s, tip2, sizeof(tip2)-1));
            for (size_t i = 0; i < icon.size(); i += 4) { icon[i] = 244; icon[i + 1] = 63; icon[i + 2] = 94; }
            CHECK(kova_win_tray_set_icon_rgba(s, icon.data(), 16, 16));
            int32_t ax = 0, ay = 0, aw = 0, ah = 0;
            CHECK(kova_win_tray_get_anchor_rect(s, &ax, &ay, &aw, &ah));
            CHECK(aw > 0 && ah > 0);
        }
        while (kova_win_poll_event(s, &ev)) {}
        SendMessageW(hwnd, WM_APP + 0x4B56, 1, WM_LBUTTONUP);
        SendMessageW(hwnd, WM_APP + 0x4B56, 1, WM_RBUTTONUP);
        SendMessageW(hwnd, WM_APP + 0x4B56, 1, WM_LBUTTONDBLCLK);
        CHECK(kova_win_poll_event(s, &ev) && ev.kind == KOVA_WIN_EV_TRAY_CLICK);
        CHECK(kova_win_poll_event(s, &ev) && ev.kind == KOVA_WIN_EV_TRAY_RCLICK);
        CHECK(kova_win_poll_event(s, &ev) && ev.kind == KOVA_WIN_EV_TRAY_DBLCLICK);
        kova_win_tray_destroy(s);
        // Second destroy must be a safe no-op.
        kova_win_tray_destroy(s);
    }
#endif
#ifdef KOVA_UI_HAS_GTK4_WINDOW_SHELL
    // GTK4 partial/subrect present, cursor, owned popup/flyout, work area & clipboard checks.
    {
        for (size_t i = 0; i < fb.size(); i += 4) { fb[i] = 0; fb[i+1] = 128; fb[i+2] = 255; fb[i+3] = 255; }
        CHECK(kova_win_present_rgba_dirty(s, fb.data(), w, h, 16, 48));
        CHECK(kova_win_present_subrect_dirty(s, fb.data(), w, h, 8, 8, 120, 80, 12, 32));
        for (uint32_t c = 0; c <= KOVA_WIN_CURSOR_NOT_ALLOWED; ++c) {
            kova_win_set_cursor(s, c);
        }
        kova_win_set_cursor(s, KOVA_WIN_CURSOR_DEFAULT);
        int32_t wx = 0, wy = 0, ww = 0, wh = 0;
        CHECK(kova_win_get_work_area(s, &wx, &wy, &ww, &wh) && ww > 0 && wh > 0);

        const uint8_t popup_title[] = "Kova GTK4 Popup";
        auto popup = kova_win_create_owned(s, popup_title, sizeof(popup_title)-1, 240, 160,
                                           KOVA_WIN_POPUP_OWNED | KOVA_WIN_POPUP_TOPMOST);
        CHECK(popup && kova_win_is_visible(popup));
        kova_win_focus(popup);
        kova_win_set_topmost(popup, false);
        kova_win_set_visible(popup, false);
        CHECK(!kova_win_is_visible(popup));
        kova_win_set_visible(popup, true);
        CHECK(kova_win_is_visible(popup));
        kova_win_destroy(popup);

        const uint8_t flyout_title[] = "Kova GTK4 Flyout";
        auto flyout = kova_win_create_owned(s, flyout_title, sizeof(flyout_title)-1, 280, 320,
                                            KOVA_WIN_POPUP_FLYOUT | KOVA_WIN_POPUP_START_HIDDEN);
        CHECK(flyout && !kova_win_is_visible(flyout));
        kova_win_set_visible(flyout, true);
        CHECK(kova_win_is_visible(flyout));
        kova_win_destroy(flyout);

        // Plain, rich (UTF-8 / HTML / CSV), and file clipboard round-trips.
        const uint8_t clip_txt[] = "hello \xe6\x96\x87 GTK4";
        kova_win_clipboard_copy(clip_txt, sizeof(clip_txt) - 1);
        const size_t clip_len = kova_win_clipboard_paste(nullptr, 0);
        CHECK(clip_len == sizeof(clip_txt) - 1);
        std::vector<uint8_t> clip_buf(clip_len, 0);
        CHECK(kova_win_clipboard_paste(clip_buf.data(), clip_buf.size()) == clip_len);
        CHECK(!std::memcmp(clip_buf.data(), clip_txt, clip_len));

        const char* parts[] = {"\xe6\x96\x87", "<b>\xe6\x96\x87</b>", "a,\xe6\x96\x87\r\n"};
        CHECK(kova_win_clipboard_set_rich(parts[0], std::strlen(parts[0]),
                                          parts[1], std::strlen(parts[1]),
                                          parts[2], std::strlen(parts[2])) == 1);
        for (int i = 0; i < 3; ++i) {
            size_t flen = 0;
            CHECK(kova_win_clipboard_get_format(i, nullptr, 0, &flen) == 1 && flen == std::strlen(parts[i]));
            std::vector<char> rbuf(flen, 0);
            CHECK(kova_win_clipboard_get_format(i, rbuf.data(), flen - 1, &flen) == 0 && rbuf[0] == 0);
            CHECK(kova_win_clipboard_get_format(i, rbuf.data(), flen, &flen) == 1);
            CHECK(!std::memcmp(rbuf.data(), parts[i], flen));
        }

        const uint8_t paths[] = "/tmp/a b.txt\0/tmp/\xe6\x96\x87.txt";
        for (bool cut : {false, true}) {
            CHECK(kova_win_clipboard_set_files(paths, sizeof(paths) - 1, cut));
            bool actual_cut = !cut;
            CHECK(kova_win_clipboard_get_files(nullptr, 0, &actual_cut) == sizeof(paths) && actual_cut == cut);
            uint8_t fbuf[sizeof(paths)]{};
            CHECK(kova_win_clipboard_get_files(fbuf, sizeof(fbuf) - 1, nullptr) == sizeof(paths) && fbuf[0] == 0);
            CHECK(kova_win_clipboard_get_files(fbuf, sizeof(fbuf), &actual_cut) == sizeof(paths));
            CHECK(!std::memcmp(fbuf, paths, sizeof(paths)) && actual_cut == cut);
        }
        CHECK(!kova_win_clipboard_set_files(nullptr, 0, false));
    }
#endif
    kova_win_destroy(s);
#ifdef _WIN32
    CHECK(test_backdrop_alpha_mode_toggle() == 0);
#endif
#ifdef __APPLE__
    CHECK(test_macos_playback() == 0);
#endif
#ifdef _WIN32
    CHECK(!IsWindow(hwnd));
#endif
#else
    CHECK(!kova_win_supported() && !kova_win_uses_kova_ui_host());
    CHECK(!kova_win_create(nullptr, 0, w, h));
#endif
    return 0;
}
