#pragma once

#include "kovar/ui/sim_window.hpp"

#include <ole2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <utility>

namespace kovar::ui_host::detail {

using Microsoft::WRL::ComPtr;

class OleApartment {
public:
    OleApartment() : initialized_(SUCCEEDED(OleInitialize(nullptr))) {}
    ~OleApartment() { if (initialized_) OleUninitialize(); }
    OleApartment(const OleApartment&) = delete;
    OleApartment& operator=(const OleApartment&) = delete;
    explicit operator bool() const { return initialized_; }

private:
    bool initialized_;
};

template<class Interface>
class TransferComObject : public Interface {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!IsEqualIID(iid, __uuidof(IUnknown)) && !IsEqualIID(iid, __uuidof(Interface)))
            return E_NOINTERFACE;
        *out = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (left == 0) delete this;
        return left;
    }

protected:
    virtual ~TransferComObject() = default;

private:
    std::atomic<ULONG> refs_{1};
};

inline CLIPFORMAT clipboard_format(std::string_view name) {
    const std::wstring wide(name.begin(), name.end());
    return static_cast<CLIPFORMAT>(RegisterClipboardFormatW(wide.c_str()));
}

using ClipboardFormats = std::map<CLIPFORMAT, ui::TransferBytes>;

// The registered HTML Format uses UTF-8 byte positions into the whole record.
inline ui::TransferBytes clipboard_html(const ui::TransferBytes& fragment) {
    constexpr std::string_view prefix = "<html><body><!--StartFragment-->";
    constexpr std::string_view suffix = "<!--EndFragment--></body></html>";
    constexpr char layout[] =
        "Version:1.0\r\nStartHTML:%010u\r\nEndHTML:%010u\r\nStartFragment:%010u\r\nEndFragment:%010u\r\n";
    char header[128];
    const auto length = static_cast<unsigned>(std::snprintf(header, sizeof(header), layout, 0u, 0u, 0u, 0u));
    const auto start = length + static_cast<unsigned>(prefix.size());
    const auto end = start + static_cast<unsigned>(fragment.size());
    std::snprintf(header, sizeof(header), layout, length, end + static_cast<unsigned>(suffix.size()), start, end);
    ui::TransferBytes bytes(header, header + length);
    bytes.insert(bytes.end(), prefix.begin(), prefix.end());
    bytes.insert(bytes.end(), fragment.begin(), fragment.end());
    bytes.insert(bytes.end(), suffix.begin(), suffix.end());
    bytes.push_back(0);
    return bytes;
}

inline std::optional<ui::TransferBytes> html_fragment(const ui::TransferBytes& bytes) {
    if (bytes.empty()) return {};
    const std::string_view html(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const auto offset = [&](std::string_view key) -> std::optional<size_t> {
        const auto at = html.find(key);
        if (at == html.npos || at >= 1024) return {};
        size_t value = 0;
        const auto from = html.data() + at + key.size();
        if (std::from_chars(from, html.data() + html.size(), value).ec != std::errc{}) return {};
        return value;
    };
    const auto first = offset("StartFragment:"), last = offset("EndFragment:");
    if (!first || !last || *first > *last || *last > bytes.size()) return {};
    return ui::TransferBytes(bytes.begin() + *first, bytes.begin() + *last);
}

inline ui::TransferBytes unicode_clipboard_text(const ui::TransferBytes& text) {
    if (text.empty()) return ui::TransferBytes(sizeof(wchar_t));
    const auto* utf8 = reinterpret_cast<const char*>(text.data());
    const auto length = static_cast<int>(text.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, length, nullptr, 0);
    if (!count) return {};
    std::wstring unicode(count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, length, unicode.data(), count))
        return {};
    const auto* start = reinterpret_cast<const uint8_t*>(unicode.c_str());
    return ui::TransferBytes(start, start + (unicode.size() + 1) * sizeof(wchar_t));
}

inline std::optional<ui::TransferBytes> utf8_clipboard_text(const ui::TransferBytes& bytes) {
    std::wstring text(bytes.size() / sizeof(wchar_t), L'\0');
    if (text.empty()) return {};
    std::memcpy(text.data(), bytes.data(), text.size() * sizeof(wchar_t));
    if (const auto end = text.find(L'\0'); end != text.npos) text.resize(end);
    if (text.empty()) return ui::TransferBytes{};
    const auto length = static_cast<int>(text.size());
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (!count || size_t(count) > ui::kMaxTransferBytes) return {};
    ui::TransferBytes utf8(count);
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length,
                             reinterpret_cast<char*>(utf8.data()), count, nullptr, nullptr)) return {};
    return utf8;
}

inline std::optional<ClipboardFormats> clipboard_formats(const ui::TransferData& data) {
    const auto envelope = ui::encode_transfer(data);
    if (!envelope || data.empty()) return {};
    ClipboardFormats formats;
    const auto envelope_format = clipboard_format(ui::kTransferEnvelope);
    if (!envelope_format) return {};
    // HGLOBAL can report a rounded size. Prefix the exact envelope length.
    ui::TransferBytes framed(4);
    for (unsigned i = 0; i < 4; ++i) framed[i] = static_cast<uint8_t>(envelope->size() >> (i * 8));
    framed.insert(framed.end(), envelope->begin(), envelope->end());
    formats.emplace(envelope_format, std::move(framed));

    std::map<std::string, const ui::TransferBytes*, std::less<>> first;
    for (const auto& item : data)
        for (const auto& [mime, bytes] : item.formats) first.try_emplace(mime, &bytes);
    const auto add = [&](std::string_view name, const ui::TransferBytes& bytes) {
        if (const auto id = clipboard_format(name)) formats.try_emplace(id, bytes);
    };
    for (const auto& [mime, bytes] : first) {
        if (mime == "text/plain") {
            if (auto text = unicode_clipboard_text(*bytes); !text.empty())
                formats.emplace(CF_UNICODETEXT, std::move(text));
        } else if (mime == "text/html") {
            add("HTML Format", clipboard_html(*bytes));
        } else if (mime == "image/png") {
            add("PNG", *bytes);
        } else if (mime == "image/jpeg") {
            add("JFIF", *bytes);
        } else if (mime == "text/tab-separated-values") {
            add("Tabular Text", *bytes);
        }
        add(mime, *bytes);
    }
    return formats;
}

class ClipboardEnum final : public TransferComObject<IEnumFORMATETC> {
public:
    explicit ClipboardEnum(std::vector<FORMATETC> formats, size_t index = 0)
        : formats_(std::move(formats)), index_(index) {}

    HRESULT STDMETHODCALLTYPE Next(ULONG count, FORMATETC* out, ULONG* fetched) override {
        if (!out || (!fetched && count != 1)) return E_POINTER;
        const size_t read = std::min<size_t>(count, formats_.size() - index_);
        std::copy_n(formats_.begin() + index_, read, out);
        index_ += read;
        if (fetched) *fetched = static_cast<ULONG>(read);
        return read == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override {
        const size_t skipped = std::min<size_t>(count, formats_.size() - index_);
        index_ += skipped;
        return skipped == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override { index_ = 0; return S_OK; }

    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        try { *out = new ClipboardEnum(formats_, index_); return S_OK; }
        catch (...) { return E_OUTOFMEMORY; }
    }

private:
    std::vector<FORMATETC> formats_;
    size_t index_;
};

class ClipboardObject final : public TransferComObject<IDataObject> {
public:
    explicit ClipboardObject(ClipboardFormats formats) : formats_(std::move(formats)) {}

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* format, STGMEDIUM* medium) override {
        if (!medium) return E_POINTER;
        *medium = {};
        const HRESULT status = QueryGetData(format);
        if (FAILED(status)) return status;
        const auto& bytes = formats_.at(format->cfFormat);
        const auto handle = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, std::max<size_t>(1, bytes.size()));
        if (!handle) return STG_E_MEDIUMFULL;
        void* target = GlobalLock(handle);
        if (!target) { GlobalFree(handle); return STG_E_MEDIUMFULL; }
        if (!bytes.empty()) std::memcpy(target, bytes.data(), bytes.size());
        GlobalUnlock(handle);
        medium->tymed = TYMED_HGLOBAL;
        medium->hGlobal = handle;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* format) override {
        if (!format) return E_POINTER;
        if (format->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (format->lindex != -1) return DV_E_LINDEX;
        if (!(format->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
        return formats_.contains(format->cfFormat) ? S_OK : DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (direction != DATADIR_GET) return E_NOTIMPL;
        try {
            std::vector<FORMATETC> entries;
            entries.reserve(formats_.size());
            for (const auto& [id, data] : formats_) entries.push_back({id, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL});
            *out = new ClipboardEnum(std::move(entries));
            return S_OK;
        } catch (...) { return E_OUTOFMEMORY; }
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* target) override {
        if (!target) return E_POINTER;
        target->ptd = nullptr;
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ClipboardFormats formats_;
};

inline ComPtr<IDataObject> make_clipboard_object(const ui::TransferData& data) {
    auto formats = clipboard_formats(data);
    ComPtr<IDataObject> object;
    if (formats) object.Attach(new ClipboardObject(std::move(*formats)));
    return object;
}

inline std::optional<ui::TransferBytes> read_medium(IDataObject& object, CLIPFORMAT format, size_t limit) {
    FORMATETC key{format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL | TYMED_ISTREAM};
    struct Medium {
        STGMEDIUM value{};
        ~Medium() { ReleaseStgMedium(&value); }
    } medium;
    if (FAILED(object.GetData(&key, &medium.value))) return {};
    if (medium.value.tymed == TYMED_HGLOBAL && medium.value.hGlobal) {
        const auto size = GlobalSize(medium.value.hGlobal);
        if (size > limit) return {};
        const auto* data = static_cast<const uint8_t*>(GlobalLock(medium.value.hGlobal));
        if (!data) return {};
        struct GlobalUnlockOnExit {
            HGLOBAL handle;
            ~GlobalUnlockOnExit() { GlobalUnlock(handle); }
        } unlock{medium.value.hGlobal};
        return ui::TransferBytes(data, data + size);
    }
    if (medium.value.tymed != TYMED_ISTREAM || !medium.value.pstm) return {};
    ui::TransferBytes bytes;
    uint8_t chunk[16 * 1024];
    while (true) {
        ULONG read = 0;
        if (FAILED(medium.value.pstm->Read(chunk, sizeof(chunk), &read)) ||
            read > sizeof(chunk) || read > limit - bytes.size()) return {};
        if (read == 0) return bytes;
        bytes.insert(bytes.end(), chunk, chunk + read);
    }
}

using ClipboardOffer = std::map<std::string, std::vector<CLIPFORMAT>, std::less<>>;

inline ClipboardOffer clipboard_offer(IDataObject& object) {
    ClipboardOffer offer;
    const auto add = [&](std::string_view mime, CLIPFORMAT format) {
        if (!format) return;
        FORMATETC request{format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL | TYMED_ISTREAM};
        if (SUCCEEDED(object.QueryGetData(&request))) offer[std::string(mime)].push_back(format);
    };
    add("text/plain", CF_UNICODETEXT);
    add("text/html", clipboard_format("HTML Format"));
    add("image/png", clipboard_format("PNG"));
    add("image/jpeg", clipboard_format("JFIF"));
    add("text/tab-separated-values", clipboard_format("Tabular Text"));
    for (auto type : {"text/plain", "text/html", "text/tab-separated-values", "image/png", "image/webp", "image/jpeg"})
        add(type, clipboard_format(type));

    ComPtr<IEnumFORMATETC> formats;
    if (SUCCEEDED(object.EnumFormatEtc(DATADIR_GET, &formats)) && formats) {
        FORMATETC format{};
        for (size_t i = 0; i < 512 && formats->Next(1, &format, nullptr) == S_OK; ++i) {
            CoTaskMemFree(format.ptd);
            if (!(format.tymed & (TYMED_HGLOBAL | TYMED_ISTREAM)) || format.dwAspect != DVASPECT_CONTENT ||
                format.lindex != -1 || format.cfFormat < 0xc000) continue;
            char name[128];
            const int count = GetClipboardFormatNameA(format.cfFormat, name, sizeof(name));
            const std::string_view mime(name, count > 0 ? count : 0);
            if (mime.starts_with("application/x-keel-") && ui::transfer_mime_supported(mime) && offer.size() < 64)
                offer[std::string(mime)].push_back(format.cfFormat);
        }
    }
    return offer;
}

inline std::optional<ui::TransferData> read_clipboard_object(IDataObject& object) {
    if (auto frame = read_medium(object, clipboard_format(ui::kTransferEnvelope), ui::kMaxTransferBytes + 64);
        frame && frame->size() >= 4) {
        const auto* b = frame->data();
        const size_t size = b[0] | uint32_t{b[1]} << 8 | uint32_t{b[2]} << 16 | uint32_t{b[3]} << 24;
        if (size <= frame->size() - 4) {
            if (auto data = ui::decode_transfer(std::span(*frame).subspan(4, size))) return data;
        }
    }
    const auto html = clipboard_format("HTML Format");
    size_t budget = ui::kMaxTransferBytes - 12;
    ui::TransferItem item;
    for (const auto& [mime, formats] : clipboard_offer(object)) {
        const size_t header = 8 + mime.size();
        if (budget < header) break;
        for (auto format : formats) {
            auto bytes = read_medium(object, format, budget - header);
            if (!bytes) continue;
            if (format == CF_UNICODETEXT) bytes = utf8_clipboard_text(*bytes);
            else if (format == html) bytes = html_fragment(*bytes);
            if (!bytes || bytes->size() > budget - header) continue;
            budget -= header + bytes->size();
            item.formats.emplace(mime, std::move(*bytes));
            break;
        }
    }
    ui::TransferData data;
    if (!item.formats.empty()) data.push_back(std::move(item));
    return data;
}

class NativeDropSource final : public TransferComObject<IDropSource> {
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD buttons) override {
        if (escape) return DRAGDROP_S_CANCEL;
        return buttons & MK_LBUTTON ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

class NativeDropTarget final : public TransferComObject<IDropTarget> {
public:
    using Scale = float (*)(HWND) noexcept;
    NativeDropTarget(HWND window, Scale scale, std::weak_ptr<ui::SimWindow> scene)
        : window_(window), scale_(scale), scene_(std::move(scene)) {}

    void set_scene(std::weak_ptr<ui::SimWindow> scene) { scene_ = std::move(scene); }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* object, DWORD, POINTL point, DWORD* effect) override {
        try {
            offer_.clear();
            if (object) {
                ui::TransferItem item;
                for (const auto& [mime, formats] : clipboard_offer(*object)) item.formats.try_emplace(mime);
                if (!item.formats.empty()) offer_.push_back(std::move(item));
            }
        } catch (...) { offer_.clear(); }
        return DragOver(0, point, effect);
    }

    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const auto allowed = std::exchange(*effect, DWORD(DROPEFFECT_NONE));
        point_ = point;
        try {
            if ((allowed & DROPEFFECT_COPY) && send(ui::DropPhase::Hover, offer_)) *effect = DROPEFFECT_COPY;
        } catch (...) {}
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE DragLeave() override {
        offer_.clear();
        try { send(ui::DropPhase::Leave, {}); }
        catch (...) {}
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Drop(IDataObject* object, DWORD, POINTL point, DWORD* effect) override {
        if (!effect) return E_POINTER;
        const auto allowed = std::exchange(*effect, DWORD(DROPEFFECT_NONE));
        point_ = point;
        offer_.clear();
        try {
            if (object && (allowed & DROPEFFECT_COPY)) {
                if (auto data = read_clipboard_object(*object); data && !data->empty() &&
                    send(ui::DropPhase::Drop, std::move(*data))) *effect = DROPEFFECT_COPY;
            }
            if (*effect == DROPEFFECT_NONE) send(ui::DropPhase::Leave, {});
        } catch (...) {}
        return S_OK;
    }

private:
    bool send(ui::DropPhase phase, ui::TransferData data) {
        const auto scene = scene_.lock();
        POINT point{point_.x, point_.y};
        if (!scene || !ScreenToClient(window_, &point)) return false;
        const auto scale = scale_(window_);
        return scene->drop_event({point.x / scale, point.y / scale, phase, std::move(data)});
    }

    HWND window_;
    Scale scale_;
    std::weak_ptr<ui::SimWindow> scene_;
    POINTL point_{};
    ui::TransferData offer_;
};

struct WinTransferState {
    ComPtr<NativeDropTarget> target;
    std::unique_ptr<OleApartment> target_apartment;
    ComPtr<IDataObject> pending_drag;
    std::optional<POINT> down;

    static constexpr wchar_t property[] = L"Kovar.Transfer";

    static WinTransferState* find(HWND window) {
        return static_cast<WinTransferState*>(GetPropW(window, property));
    }

    static WinTransferState* get(HWND window) {
        if (auto* state = find(window)) return state;
        auto state = std::make_unique<WinTransferState>();
        return SetPropW(window, property, state.get()) ? state.release() : nullptr;
    }

    void unbind_drop(HWND window) {
        if (!target) return;
        target->set_scene({});
        RevokeDragDrop(window);
        target.Reset();
        target_apartment.reset();
    }

    static void close(HWND window) {
        auto state = std::unique_ptr<WinTransferState>(static_cast<WinTransferState*>(RemovePropW(window, property)));
        if (state) state->unbind_drop(window);
    }
};

} // namespace kovar::ui_host::detail
