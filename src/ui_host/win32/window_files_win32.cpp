#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "kova/pal/kova_window_shell.h"
#include <windows.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <cstring>
#include <string>

#ifdef _MSC_VER
#pragma comment(lib, "ole32")
#pragma comment(lib, "shell32")
#pragma comment(lib, "user32")
#pragma comment(lib, "uuid")
#endif

namespace {
struct Block {
    HGLOBAL handle;
    explicit Block(size_t bytes) : handle(GlobalAlloc(GHND, bytes)) {}
    explicit Block(HGLOBAL data) : handle(data) {}
    Block(const Block&) = delete;
    ~Block() { if (handle) GlobalFree(handle); }
    bool publish(UINT format) {
        if (!SetClipboardData(format, handle)) return false;
        handle = nullptr;
        return true;
    }
};

HGLOBAL make_drop(const uint8_t* paths, size_t len) {
    if (!paths || !len || len > INT_MAX) return nullptr;
    auto bytes = reinterpret_cast<const char*>(paths);
    if (!bytes[len-1]) --len;
    if (!len || !bytes[0] || !bytes[len-1]) return nullptr;
    for (size_t i = 1; i < len; ++i)
        if (!bytes[i] && !bytes[i-1]) return nullptr;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, int(len), nullptr, 0);
    if (!n) return nullptr;
    // GHND zeroes both the last path terminator and the list terminator.
    Block mem(sizeof(DROPFILES) + (size_t(n)+2)*sizeof(wchar_t));
    auto drop = static_cast<DROPFILES*>(GlobalLock(mem.handle));
    if (!drop) return nullptr;
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, int(len),
                                      reinterpret_cast<wchar_t*>(drop + 1), n);
    GlobalUnlock(mem.handle);
    if (written != n) return nullptr;
    auto result = mem.handle;
    mem.handle = nullptr;
    return result;
}

UINT effect_format() { return RegisterClipboardFormatW(L"Preferred DropEffect"); }

struct Clipboard {
    HWND owner = nullptr;
    bool opened;
    explicit Clipboard(bool write) {
        if (write) owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0,
                                          HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        opened = (!write || owner) && OpenClipboard(owner);
    }
    ~Clipboard() {
        if (opened) CloseClipboard();
        if (owner) DestroyWindow(owner);
    }
};

// OLE may retain the data object past DoDragDrop. Own the payload independently
// of both the shell and the caller, and give each reader a fresh HGLOBAL.
class FileDrag final : public IDataObject, public IDropSource {
    LONG refs = 1;
    HGLOBAL files;
public:
    explicit FileDrag(HGLOBAL data) : files(data) {}
    ~FileDrag() { GlobalFree(files); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id == IID_IUnknown || id == IID_IDataObject) *out = static_cast<IDataObject*>(this);
        else if (id == IID_IDropSource) *out = static_cast<IDropSource*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        auto n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape || (keys & MK_RBUTTON)) return DRAGDROP_S_CANCEL;
        return (keys & MK_LBUTTON) ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* f) override {
        if (!f) return E_POINTER;
        if (f->cfFormat != CF_HDROP) return DV_E_FORMATETC;
        if (f->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (f->lindex != -1) return DV_E_LINDEX;
        return (f->tymed & TYMED_HGLOBAL) ? S_OK : DV_E_TYMED;
    }
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* f, STGMEDIUM* out) override {
        if (!out) return E_POINTER;
        *out = {};
        HRESULT hr = QueryGetData(f);
        if (FAILED(hr)) return hr;
        out->hGlobal = OleDuplicateData(files, CF_HDROP, GMEM_MOVEABLE);
        if (!out->hGlobal) return E_OUTOFMEMORY;
        out->tymed = TYMED_HGLOBAL;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
        if (dir != DATADIR_GET) return E_NOTIMPL;
        FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        return SHCreateStdEnumFmtEtc(1, &format, out);
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
};
}

// Internal factory also exercised by the native format negotiation tests.
IDataObject* shell_file_data(const uint8_t* paths, size_t len) {
    auto data = make_drop(paths, len);
    if (!data) return nullptr;
    auto* drag = new (std::nothrow) FileDrag(data);
    if (!drag) GlobalFree(data);
    return drag;
}

void shell_release_drag_capture(kova_win_shell_t* win);

bool kova_win_begin_file_drag(kova_win_shell_t* win, const uint8_t* paths, size_t len, bool move) {
    if (!win || FAILED(OleInitialize(nullptr))) return false;
    struct OleScope { ~OleScope() { OleUninitialize(); } } scope;
    Microsoft::WRL::ComPtr<IDataObject> data;
    data.Attach(shell_file_data(paths, len));
    Microsoft::WRL::ComPtr<IDropSource> source;
    if (!data || FAILED(data.As(&source))) return false;
    shell_release_drag_capture(win);
    DWORD effect = DROPEFFECT_NONE;
    DWORD allowed = DROPEFFECT_COPY | (move ? DROPEFFECT_MOVE : 0);
    return DoDragDrop(data.Get(), source.Get(), allowed, &effect) == DRAGDROP_S_DROP &&
           (effect & allowed);
}

bool kova_win_clipboard_set_files(const uint8_t* paths, size_t len, bool cut) {
    UINT format = effect_format();
    if (!format) return false;
    Block effect(sizeof(DWORD));
    auto p = static_cast<DWORD*>(GlobalLock(effect.handle));
    if (!p) return false;
    *p = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    GlobalUnlock(effect.handle);
    Block files(make_drop(paths, len));
    if (!files.handle) return false;
    Clipboard clipboard(true);
    if (!clipboard.opened || !EmptyClipboard() || !effect.publish(format)) return false;
    if (files.publish(CF_HDROP)) return true;
    EmptyClipboard();
    return false;
}

size_t kova_win_clipboard_get_files(uint8_t* out, size_t cap, bool* cut) try {
    if (cut) *cut = false;
    Clipboard clipboard(false);
    if (!clipboard.opened) return 0;
    auto files = static_cast<HDROP>(GetClipboardData(CF_HDROP));
    if (!files) return 0;
    std::string result;
    const UINT count = DragQueryFileW(files, UINT_MAX, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        UINT n = DragQueryFileW(files, i, nullptr, 0);
        if (!n || n >= INT_MAX) return 0;
        std::wstring path(n+1, 0);
        if (DragQueryFileW(files, i, path.data(), n+1) != n) return 0;
        int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(), n+1,
                                       nullptr, 0, nullptr, nullptr);
        if (!size) return 0;
        size_t pos = result.size();
        result.resize(pos + size);
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(), n+1,
                                 result.data()+pos, size, nullptr, nullptr)) return 0;
    }
    auto effect = GetClipboardData(effect_format());
    if (cut && effect && GlobalSize(effect) >= sizeof(DWORD)) {
        if (auto p = static_cast<const DWORD*>(GlobalLock(effect))) {
            *cut = (*p & DROPEFFECT_MOVE) != 0;
            GlobalUnlock(effect);
        }
    }
    if (out && cap >= result.size()) memcpy(out, result.data(), result.size());
    return result.size();
} catch (...) { return 0; }
