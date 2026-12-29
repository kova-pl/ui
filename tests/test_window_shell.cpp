#include "kova/pal/kova_window_shell.h"
#include <cstdio>
#include <fstream>
#include <cstring>
#include <vector>
#include <thread>
#include <atomic>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <string>
// Internal C++ probes, not part of the DLL ABI.
unsigned shell_present_count(kova_win_shell_t*);
COLORREF shell_gpu_pixel(kova_win_shell_t*, UINT, UINT);
void shell_force_software(kova_win_shell_t*);
#endif

#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

int main() {
    static_assert(sizeof(kova_win_event_c_t) == 152);
    uint8_t a[] = {1, 2, 3, 4, 0, 5, 6, 7, 8};
    kova_win_rgba_to_bgra_rows(a, 5, a, 5, 1, 2);
    CHECK(a[0] == 3 && a[2] == 1 && a[4] == 0 && a[5] == 7 && a[8] == 8);
    auto before = kova_win_monotonic_ns();
    kova_win_sleep_ms(2);
    CHECK(kova_win_monotonic_ns() > before);
    CHECK(!kova_win_create(nullptr, 0, 0, 1));
    CHECK(!kova_win_wake(nullptr));
    constexpr uint32_t w = 320, h = 200;
    std::vector<uint8_t> fb(w*h*4, 255);
    for (size_t i = 0; i < fb.size(); i += 4) fb[i+1] = fb[i+2] = 0;
    const uint8_t file[] = "shell-frame.png";
    CHECK(kova_win_save_png_rgba(fb.data(), w, h, file, sizeof(file)-1));
    std::ifstream f("shell-frame.png", std::ios::binary);
    uint8_t sig[8];
    CHECK(f.read(reinterpret_cast<char*>(sig), 8) && !std::memcmp(sig, "\211PNG\r\n\032\n", 8));
    f.close();
#if defined(_WIN32) || defined(__APPLE__)
    CHECK(kova_win_supported() && kova_win_uses_kova_ui_host());
    auto s = kova_win_create(nullptr, 0, w, h);
    CHECK(s);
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
    HWND hwnd = FindWindowW(L"Kova.Win32NativeHost", L"Kova Window Shell Test");
    CHECK(hwnd && IsWindowVisible(hwnd) && cw == w && ch == h);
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
    (void)kova_win_clipboard_paste(nullptr, 0); // Never overwrite the user's clipboard.
#endif
    kova_win_chrome_state_c_t chrome{cw/scale, ch/scale, 30};
    kova_win_sync_ui_tree(s, &chrome);
    CHECK(kova_win_host_scene_node_count(s) == 5);
#ifdef _WIN32
    UpdateWindow(hwnd);
    kova_win_sync_ui_tree(s, &chrome);
    CHECK(!GetUpdateRect(hwnd, nullptr, FALSE));
    const auto light = pixel(8, 8);
    chrome.is_dark = true;
    kova_win_sync_ui_tree(s, &chrome);
    RECT damage{};
    CHECK(GetUpdateRect(hwnd, &damage, FALSE));
    CHECK(damage.top == 0 && damage.bottom == LONG(30*scale + .5f));
    UpdateWindow(hwnd);
    CHECK(SendMessageW(hwnd, WM_ERASEBKGND, 0, 0) == 1);
    CHECK(light != CLR_INVALID && light != pixel(8, 8));
    CHECK(pixel(0, damage.bottom) == RGB(0,255,255));
    if (presents) {
        CHECK(shell_present_count(s) > presents);
        CHECK(shell_gpu_pixel(s, 0, damage.bottom) == RGB(0,255,255));
    }
    RECT pending{2, 150, 30, 160};
    InvalidateRect(hwnd, &pending, FALSE);
    uint8_t tab[] = "A";
    chrome.tab_utf8 = tab;
    chrome.tab_len = 1;
    kova_win_sync_ui_tree(s, &chrome);
    CHECK(GetUpdateRect(hwnd, &damage, FALSE) && damage.bottom == 160);
    UpdateWindow(hwnd);
    tab[0] = 'B';
    kova_win_sync_ui_tree(s, &chrome);
    CHECK(GetUpdateRect(hwnd, &damage, FALSE) && damage.bottom == LONG(30*scale + .5f));
    UpdateWindow(hwnd);
    shell_force_software(s);
    CHECK(kova_win_present_rgba(s, fb.data(), w, h));
    HDC screen = GetDC(hwnd);
    CHECK(GetPixel(screen, 16, damage.bottom+1) == RGB(0,0,255));
    ReleaseDC(hwnd, screen);
#endif
    kova_win_set_appearance(s, true, KOVA_WIN_BACKDROP_MICA);
    kova_win_set_backdrop(s, KOVA_WIN_BACKDROP_NONE);
    const uint8_t generic[] = "Files";
    kova_win_sync_generic_chrome(s, cw/scale, ch/scale, false, generic, sizeof(generic)-1);
    CHECK(kova_win_host_scene_node_count(s) == 1);
#ifdef _WIN32
    wchar_t caption[32]{};
    CHECK(GetWindowTextW(hwnd, caption, 32) == 5 && !wcscmp(caption, L"Files"));
#endif
    kova_win_sync_ui_tree(s, &chrome);
    CHECK(kova_win_host_scene_node_count(s) == 5);
    kova_win_destroy(s);
#ifdef _WIN32
    CHECK(!IsWindow(hwnd));
#endif
#else
    CHECK(!kova_win_supported() && !kova_win_uses_kova_ui_host());
    CHECK(!kova_win_create(nullptr, 0, w, h));
#endif
    return 0;
}
