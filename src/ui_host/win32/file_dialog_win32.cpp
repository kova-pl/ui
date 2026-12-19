// SPDX-License-Identifier: Apache-2.0 OR MIT
// Cross-platform native file/directory dialog bridge — Windows COM IFileDialog backend (KOV-1777).
// Exports zero-exception C ABI `kova_win32_show_file_dialog` backed by IFileOpenDialog / IFileSaveDialog.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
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

constexpr uint32_t kModeOpenFile = 0;
constexpr uint32_t kModeOpenMultiple = 1;
constexpr uint32_t kModeOpenDirectory = 2;
constexpr uint32_t kModeSaveFile = 3;

constexpr uint32_t kFlagShowHidden = 1u << 0;

constexpr int32_t kStatusAccepted = 0;
constexpr int32_t kStatusCancelled = 1;
constexpr int32_t kStatusUnavailable = 2;
constexpr int32_t kStatusError = -1;
constexpr int32_t kStatusBufferTooSmall = -2;

int32_t write_payload(
    std::string_view payload,
    char* out_buf,
    size_t out_cap,
    size_t* out_len,
    int32_t ok_status) noexcept {
    if (out_len != nullptr) {
        *out_len = payload.size();
    }
    if (payload.empty()) {
        if (out_buf != nullptr && out_cap > 0) {
            out_buf[0] = '\0';
        }
        return ok_status;
    }
    if (out_buf == nullptr || payload.size() > out_cap) {
        return ok_status == kStatusError ? kStatusError : kStatusBufferTooSmall;
    }
    std::memcpy(out_buf, payload.data(), payload.size());
    if (payload.size() < out_cap) {
        out_buf[payload.size()] = '\0';
    }
    return ok_status;
}

bool is_headless_env() noexcept {
    const char* env = std::getenv("KOVA_HEADLESS");
    return env != nullptr && env[0] == '1' && env[1] == '\0';
}

#if defined(_WIN32)
using Microsoft::WRL::ComPtr;

class ScopedComInit {
public:
    ScopedComInit() noexcept {
        hr_ = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        should_uninit_ = SUCCEEDED(hr_);
    }
    ~ScopedComInit() noexcept {
        if (should_uninit_) {
            CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    bool ok() const noexcept {
        return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT hr_ = E_FAIL;
    bool should_uninit_ = false;
};

std::wstring utf8_to_utf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string utf16_to_utf8(const wchar_t* wide) {
    if (wide == nullptr || wide[0] == L'\0') {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide, -1, out.data(), needed - 1, nullptr, nullptr);
    return out;
}

std::string normalize_ext(std::string_view raw) {
    while (!raw.empty() && raw.front() == '.') {
        raw.remove_prefix(1);
    }
    if (raw.empty() || raw == "*") {
        return {};
    }
    return std::string(raw);
}

std::vector<std::pair<std::wstring, std::wstring>> parse_filter_specs(const char* spec_utf8) {
    std::vector<std::pair<std::wstring, std::wstring>> owned;
    if (spec_utf8 == nullptr || spec_utf8[0] == '\0') {
        return owned;
    }
    std::string_view view(spec_utf8);
    size_t line_start = 0;
    while (line_start <= view.size()) {
        size_t line_end = view.find('\n', line_start);
        if (line_end == std::string_view::npos) {
            line_end = view.size();
        }
        std::string_view line = view.substr(line_start, line_end - line_start);
        if (!line.empty()) {
            size_t tab = line.find('\t');
            std::string_view name_sv = (tab == std::string_view::npos) ? line : line.substr(0, tab);
            std::string pattern;
            if (tab != std::string_view::npos) {
                size_t pos = tab + 1;
                while (pos <= line.size()) {
                    size_t next = line.find('\t', pos);
                    if (next == std::string_view::npos) {
                        next = line.size();
                    }
                    std::string ext = normalize_ext(line.substr(pos, next - pos));
                    if (!ext.empty()) {
                        if (!pattern.empty()) {
                            pattern.push_back(';');
                        }
                        pattern.append("*.");
                        pattern.append(ext);
                    }
                    if (next == line.size()) {
                        break;
                    }
                    pos = next + 1;
                }
            }
            if (pattern.empty()) {
                pattern = "*.*";
            }
            if (!name_sv.empty()) {
                owned.emplace_back(utf8_to_utf16(name_sv), utf8_to_utf16(pattern));
            }
        }
        if (line_end == view.size()) {
            break;
        }
        line_start = line_end + 1;
    }
    return owned;
}

std::string shell_item_path_utf8(IShellItem* item) {
    if (item == nullptr) {
        return {};
    }
    PWSTR wpath = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &wpath)) || wpath == nullptr) {
        return {};
    }
    std::string result = utf16_to_utf8(wpath);
    CoTaskMemFree(wpath);
    return result;
}
#endif

} // namespace

extern "C" int32_t kova_win32_show_file_dialog(
    uint32_t mode,
    const char* title_utf8,
    const char* default_dir_utf8,
    const char* default_name_utf8,
    const char* filters_spec_utf8,
    uint32_t flags,
    char* out_buf,
    size_t out_cap,
    size_t* out_len) noexcept {
    if (out_len != nullptr) {
        *out_len = 0;
    }
    if (mode > kModeSaveFile) {
        return write_payload("invalid file dialog mode", out_buf, out_cap, out_len, kStatusError);
    }
    if (is_headless_env()) {
        return kStatusUnavailable;
    }

#if !defined(_WIN32)
    (void)title_utf8;
    (void)default_dir_utf8;
    (void)default_name_utf8;
    (void)filters_spec_utf8;
    (void)flags;
    return kStatusUnavailable;
#else
    try {
        ScopedComInit com;
        if (!com.ok()) {
            return write_payload("COM initialization failed", out_buf, out_cap, out_len, kStatusError);
        }

        ComPtr<IFileDialog> dialog;
        ComPtr<IFileOpenDialog> open_dialog;
        HRESULT hr = E_FAIL;
        if (mode == kModeSaveFile) {
            ComPtr<IFileSaveDialog> save_dialog;
            hr = CoCreateInstance(
                CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&save_dialog));
            if (SUCCEEDED(hr)) {
                dialog = save_dialog;
            }
        } else {
            hr = CoCreateInstance(
                CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&open_dialog));
            if (SUCCEEDED(hr)) {
                dialog = open_dialog;
            }
        }
        if (FAILED(hr) || !dialog) {
            return write_payload("failed to create Win32 IFileDialog", out_buf, out_cap, out_len, kStatusError);
        }

        FILEOPENDIALOGOPTIONS opts = 0;
        if (SUCCEEDED(dialog->GetOptions(&opts))) {
            opts |= FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR;
            if (mode == kModeOpenDirectory) {
                opts |= FOS_PICKFOLDERS;
            }
            if (mode == kModeOpenMultiple) {
                opts |= FOS_ALLOWMULTISELECT;
            }
            if (mode == kModeSaveFile) {
                opts |= FOS_OVERWRITEPROMPT;
            }
            if ((flags & kFlagShowHidden) != 0) {
                opts |= FOS_FORCESHOWHIDDEN;
            }
            dialog->SetOptions(opts);
        }

        if (title_utf8 != nullptr && title_utf8[0] != '\0') {
            const std::wstring wtitle = utf8_to_utf16(title_utf8);
            if (!wtitle.empty()) {
                dialog->SetTitle(wtitle.c_str());
            }
        }
        if (default_dir_utf8 != nullptr && default_dir_utf8[0] != '\0') {
            const std::wstring wdir = utf8_to_utf16(default_dir_utf8);
            if (!wdir.empty()) {
                ComPtr<IShellItem> folder;
                if (SUCCEEDED(SHCreateItemFromParsingName(wdir.c_str(), nullptr, IID_PPV_ARGS(&folder))) && folder) {
                    dialog->SetFolder(folder.Get());
                }
            }
        }
        if (default_name_utf8 != nullptr && default_name_utf8[0] != '\0') {
            const std::wstring wname = utf8_to_utf16(default_name_utf8);
            if (!wname.empty()) {
                dialog->SetFileName(wname.c_str());
            }
        }

        const auto owned_specs = (mode != kModeOpenDirectory)
            ? parse_filter_specs(filters_spec_utf8)
            : std::vector<std::pair<std::wstring, std::wstring>>{};
        std::vector<COMDLG_FILTERSPEC> c_specs;
        if (!owned_specs.empty()) {
            c_specs.reserve(owned_specs.size());
            for (const auto& kv : owned_specs) {
                c_specs.push_back(COMDLG_FILTERSPEC{kv.first.c_str(), kv.second.c_str()});
            }
            dialog->SetFileTypes(static_cast<UINT>(c_specs.size()), c_specs.data());
            dialog->SetFileTypeIndex(1);
        }

        const HRESULT show_hr = dialog->Show(nullptr);
        if (show_hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
            return kStatusCancelled;
        }
        if (FAILED(show_hr)) {
            return write_payload("Win32 IFileDialog::Show failed", out_buf, out_cap, out_len, kStatusError);
        }

        std::string payload;
        if (mode == kModeOpenMultiple && open_dialog) {
            ComPtr<IShellItemArray> items;
            if (FAILED(open_dialog->GetResults(&items)) || !items) {
                return write_payload("Win32 IFileOpenDialog::GetResults failed", out_buf, out_cap, out_len, kStatusError);
            }
            DWORD count = 0;
            if (FAILED(items->GetCount(&count)) || count == 0) {
                return kStatusCancelled;
            }
            bool first = true;
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IShellItem> item;
                if (SUCCEEDED(items->GetItemAt(i, &item)) && item) {
                    std::string p = shell_item_path_utf8(item.Get());
                    if (!p.empty()) {
                        if (!first) {
                            payload.push_back('\0');
                        }
                        payload.append(p);
                        first = false;
                    }
                }
            }
            if (payload.empty()) {
                return write_payload("Win32 file dialog returned no valid paths", out_buf, out_cap, out_len, kStatusError);
            }
        } else {
            ComPtr<IShellItem> item;
            if (FAILED(dialog->GetResult(&item)) || !item) {
                return write_payload("Win32 IFileDialog::GetResult failed", out_buf, out_cap, out_len, kStatusError);
            }
            payload = shell_item_path_utf8(item.Get());
            if (payload.empty()) {
                return write_payload("Win32 file dialog returned empty path", out_buf, out_cap, out_len, kStatusError);
            }
        }

        return write_payload(payload, out_buf, out_cap, out_len, kStatusAccepted);
    } catch (...) {
        return write_payload("unhandled exception in Win32 file dialog", out_buf, out_cap, out_len, kStatusError);
    }
#endif
}
