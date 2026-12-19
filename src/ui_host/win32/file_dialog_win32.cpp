// SPDX-License-Identifier: Apache-2.0 OR MIT
// Cross-platform native file/directory dialog bridge — Windows COM IFileDialog backend (KOV-1777).
// Exports zero-exception C ABI `kova_win32_show_file_dialog` backed by IFileOpenDialog / IFileSaveDialog.

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <wrl/client.h>
#endif

namespace {

[[maybe_unused]] constexpr uint32_t kModeOpenFile = 0, kModeOpenMultiple = 1, kModeOpenDirectory = 2, kModeSaveFile = 3;
[[maybe_unused]] constexpr uint32_t kFlagShowHidden = 1u << 0;
[[maybe_unused]] constexpr int32_t kStatusAccepted = 0, kStatusCancelled = 1, kStatusUnavailable = 2, kStatusError = -1, kStatusBufferTooSmall = -2;

int32_t write_payload(std::string_view payload, char* out_buf, size_t out_cap, size_t* out_len, int32_t ok_status) noexcept {
    if (payload.empty()) {
        if (out_len) *out_len = 0;
        if (out_buf && out_cap > 0) out_buf[0] = '\0';
        return ok_status;
    }
    if (ok_status == kStatusError) {
        if (!out_buf || out_cap == 0) { if (out_len) *out_len = 0; return kStatusError; }
        const size_t n = payload.size() <= out_cap ? payload.size() : (out_cap > 1 ? out_cap - 1 : out_cap);
        std::memcpy(out_buf, payload.data(), n);
        if (n < out_cap) out_buf[n] = '\0';
        if (out_len) *out_len = n;
        return kStatusError;
    }
    if (out_len) *out_len = payload.size();
    if (!out_buf || payload.size() > out_cap) return kStatusBufferTooSmall;
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) out_buf[payload.size()] = '\0';
    return ok_status;
}

bool is_headless_env() noexcept {
    const char* env = std::getenv("KOVA_HEADLESS");
    if (env && env[0] == '1' && env[1] == '\0') return true;
#if defined(_WIN32)
    HWINSTA ws = GetProcessWindowStation();
    USEROBJECTFLAGS uof{};
    if (ws && GetUserObjectInformationW(ws, UOI_FLAGS, &uof, sizeof(uof), nullptr) && (uof.dwFlags & WSF_VISIBLE) == 0) {
        return true;
    }
#endif
    return false;
}

#if defined(_WIN32)
using Microsoft::WRL::ComPtr;

class ScopedComInit {
public:
    ScopedComInit() noexcept {
        hr_ = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        should_uninit_ = SUCCEEDED(hr_);
    }
    ~ScopedComInit() noexcept { if (should_uninit_) CoUninitialize(); }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
    bool ok() const noexcept { return SUCCEEDED(hr_); }
    bool changed_mode() const noexcept { return hr_ == RPC_E_CHANGED_MODE; }
private:
    HRESULT hr_ = E_FAIL;
    bool should_uninit_ = false;
};

std::wstring utf8_to_utf16(std::string_view utf8) {
    if (utf8.empty() || utf8.size() > static_cast<size_t>(INT_MAX)) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed) <= 0) return {};
    return out;
}

std::string utf16_to_utf8(const wchar_t* wide) {
    if (!wide || wide[0] == L'\0') return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed - 1, nullptr, nullptr);
    return out;
}

std::string normalize_ext(std::string_view raw) {
    if (raw == "*" || raw == "*.*" || raw == ".*") return {};
    if (raw.size() >= 2 && raw[0] == '*' && raw[1] == '.') raw.remove_prefix(2);
    while (!raw.empty() && raw.front() == '.') raw.remove_prefix(1);
    if (raw.empty() || raw == "*" || raw.find_first_of(";*?:") != std::string_view::npos) return {};
    return std::string(raw);
}

struct ParsedWin32Filters {
    std::vector<std::pair<std::wstring, std::wstring>> specs;
    std::wstring first_ext;
};

ParsedWin32Filters parse_filter_specs(const char* spec_utf8) {
    ParsedWin32Filters res;
    if (!spec_utf8 || spec_utf8[0] == '\0') return res;
    std::string_view view(spec_utf8);
    for (size_t line_start = 0; line_start <= view.size();) {
        size_t line_end = view.find('\n', line_start);
        if (line_end == std::string_view::npos) line_end = view.size();
        std::string_view line = view.substr(line_start, line_end - line_start);
        if (!line.empty()) {
            size_t tab = line.find('\t');
            std::string_view name_sv = (tab == std::string_view::npos) ? line : line.substr(0, tab);
            std::string pattern;
            bool allow_all = (tab == std::string_view::npos);
            if (tab != std::string_view::npos) {
                for (size_t pos = tab + 1; pos <= line.size();) {
                    size_t next = line.find('\t', pos);
                    if (next == std::string_view::npos) next = line.size();
                    std::string_view raw = line.substr(pos, next - pos);
                    if (raw == "*" || raw == "*.*" || raw == ".*") {
                        allow_all = true;
                    } else if (std::string ext = normalize_ext(raw); !ext.empty()) {
                        if (res.first_ext.empty()) res.first_ext = utf8_to_utf16(ext);
                        if (!pattern.empty()) pattern.push_back(';');
                        pattern.append("*.").append(ext);
                    }
                    if (next == line.size()) break;
                    pos = next + 1;
                }
            }
            if (allow_all || pattern.empty()) pattern = "*.*";
            if (!name_sv.empty()) res.specs.emplace_back(utf8_to_utf16(name_sv), utf8_to_utf16(pattern));
        }
        if (line_end == view.size()) break;
        line_start = line_end + 1;
    }
    return res;
}

std::string shell_item_path_utf8(IShellItem* item) {
    if (!item) return {};
    PWSTR wpath = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &wpath)) || !wpath) return {};
    std::string result = utf16_to_utf8(wpath);
    CoTaskMemFree(wpath);
    return result;
}

struct DialogOutcome { int32_t status = kStatusCancelled; std::string payload; };

DialogOutcome run_win32_dialog_sta(
    uint32_t mode, const char* title_utf8, const char* default_dir_utf8,
    const char* default_name_utf8, const char* filters_spec_utf8, uint32_t flags, HWND owner) {
    ComPtr<IFileDialog> dialog;
    ComPtr<IFileOpenDialog> open_dialog;
    HRESULT hr = E_FAIL;
    if (mode == kModeSaveFile) {
        ComPtr<IFileSaveDialog> save_dialog;
        hr = CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&save_dialog));
        if (SUCCEEDED(hr)) dialog = save_dialog;
    } else {
        hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&open_dialog));
        if (SUCCEEDED(hr)) dialog = open_dialog;
    }
    if (FAILED(hr) || !dialog) return {kStatusError, "failed to create Win32 IFileDialog"};

    FILEOPENDIALOGOPTIONS opts = 0;
    if (SUCCEEDED(dialog->GetOptions(&opts))) {
        opts |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR;
        if (mode == kModeOpenDirectory) opts |= FOS_PICKFOLDERS;
        if (mode == kModeOpenMultiple) opts |= FOS_ALLOWMULTISELECT;
        if (mode == kModeSaveFile) opts |= FOS_OVERWRITEPROMPT;
        if ((flags & kFlagShowHidden) != 0) opts |= FOS_FORCESHOWHIDDEN;
        dialog->SetOptions(opts);
    }
    if (title_utf8 && title_utf8[0] != '\0') {
        if (auto w = utf8_to_utf16(title_utf8); !w.empty()) dialog->SetTitle(w.c_str());
    }
    if (default_dir_utf8 && default_dir_utf8[0] != '\0') {
        if (auto w = utf8_to_utf16(default_dir_utf8); !w.empty()) {
            ComPtr<IShellItem> folder;
            if (SUCCEEDED(SHCreateItemFromParsingName(w.c_str(), nullptr, IID_PPV_ARGS(&folder))) && folder) {
                dialog->SetFolder(folder.Get());
            }
        }
    }
    if (default_name_utf8 && default_name_utf8[0] != '\0') {
        if (auto w = utf8_to_utf16(default_name_utf8); !w.empty()) dialog->SetFileName(w.c_str());
    }

    const ParsedWin32Filters parsed = (mode != kModeOpenDirectory) ? parse_filter_specs(filters_spec_utf8) : ParsedWin32Filters{};
    std::vector<COMDLG_FILTERSPEC> c_specs;
    if (!parsed.specs.empty()) {
        c_specs.reserve(parsed.specs.size());
        for (const auto& kv : parsed.specs) c_specs.push_back(COMDLG_FILTERSPEC{kv.first.c_str(), kv.second.c_str()});
        dialog->SetFileTypes(static_cast<UINT>(c_specs.size()), c_specs.data());
        dialog->SetFileTypeIndex(1);
    }
    if (mode == kModeSaveFile && !parsed.first_ext.empty()) dialog->SetDefaultExtension(parsed.first_ext.c_str());

    const HRESULT show_hr = dialog->Show(owner);
    if (show_hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {kStatusCancelled, {}};
    if (FAILED(show_hr)) return {kStatusError, "Win32 IFileDialog::Show failed"};

    std::string payload;
    if (mode == kModeOpenMultiple && open_dialog) {
        ComPtr<IShellItemArray> items;
        if (FAILED(open_dialog->GetResults(&items)) || !items) return {kStatusError, "Win32 IFileOpenDialog::GetResults failed"};
        DWORD count = 0;
        if (FAILED(items->GetCount(&count)) || count == 0) return {kStatusCancelled, {}};
        bool first = true;
        for (DWORD i = 0; i < count; ++i) {
            ComPtr<IShellItem> item;
            if (SUCCEEDED(items->GetItemAt(i, &item)) && item) {
                if (std::string p = shell_item_path_utf8(item.Get()); !p.empty()) {
                    if (!first) payload.push_back('\0');
                    payload.append(p);
                    first = false;
                }
            }
        }
        if (payload.empty()) return {kStatusError, "Win32 file dialog returned no valid paths"};
    } else {
        ComPtr<IShellItem> item;
        if (FAILED(dialog->GetResult(&item)) || !item) return {kStatusError, "Win32 IFileDialog::GetResult failed"};
        payload = shell_item_path_utf8(item.Get());
        if (payload.empty()) return {kStatusError, "Win32 file dialog returned empty path"};
    }
    return {kStatusAccepted, std::move(payload)};
}
#endif

} // namespace

extern "C" int32_t kova_win32_show_file_dialog(
    uint32_t mode, const char* title_utf8, const char* default_dir_utf8, const char* default_name_utf8,
    const char* filters_spec_utf8, uint32_t flags, char* out_buf, size_t out_cap, size_t* out_len) noexcept {
    if (out_len) *out_len = 0;
    if (mode > kModeSaveFile) return write_payload("invalid file dialog mode", out_buf, out_cap, out_len, kStatusError);
    if (is_headless_env()) return kStatusUnavailable;

#if !defined(_WIN32)
    (void)title_utf8; (void)default_dir_utf8; (void)default_name_utf8; (void)filters_spec_utf8; (void)flags;
    return kStatusUnavailable;
#else
    try {
        HWND owner = GetActiveWindow();
        ScopedComInit com;
        DialogOutcome out{};
        if (com.changed_mode()) {
            // Current thread is MTA; run IFileDialog on a dedicated STA thread.
            std::thread worker([&]() {
                try {
                    ScopedComInit sta;
                    if (!sta.ok()) { out = {kStatusError, "STA COM initialization failed"}; return; }
                    out = run_win32_dialog_sta(mode, title_utf8, default_dir_utf8, default_name_utf8, filters_spec_utf8, flags, owner);
                } catch (...) {
                    out = {kStatusError, "unhandled exception in Win32 file dialog"};
                }
            });
            worker.join();
        } else if (!com.ok()) {
            return write_payload("COM initialization failed", out_buf, out_cap, out_len, kStatusError);
        } else {
            out = run_win32_dialog_sta(mode, title_utf8, default_dir_utf8, default_name_utf8, filters_spec_utf8, flags, owner);
        }
        if (out.status == kStatusCancelled || out.status == kStatusUnavailable) return out.status;
        return write_payload(out.payload, out_buf, out_cap, out_len, out.status);
    } catch (...) {
        return write_payload("unhandled exception in Win32 file dialog", out_buf, out_cap, out_len, kStatusError);
    }
#endif
}
