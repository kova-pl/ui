#pragma once

#if defined(_WIN32) && (defined(KOVA_UI_WIN32_INBOX_ICU) || defined(KOVA_UI_USE_WIN32_INBOX_ICU))
#include <icu.h>
#else
#include <unicode/ubidi.h>
#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/unorm2.h>
#include <unicode/ustring.h>
#include <unicode/utf8.h>
#include <unicode/utf16.h>
#endif

#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace kova::ui::icu_detail {

inline std::u16string utf8_to_utf16(std::string_view text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
        throw std::length_error("UTF-8 string exceeds ICU length limit");
    int32_t out_len = 0;
    UErrorCode status = U_ZERO_ERROR;
    u_strFromUTF8WithSub(nullptr, 0, &out_len, text.data(), static_cast<int32_t>(text.size()),
                         0xFFFD, nullptr, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status))
        throw std::runtime_error("UTF-8 to UTF-16 conversion failed");
    std::u16string out(static_cast<size_t>(out_len), u'\0');
    status = U_ZERO_ERROR;
    u_strFromUTF8WithSub(reinterpret_cast<UChar*>(out.data()), out_len, &out_len,
                         text.data(), static_cast<int32_t>(text.size()),
                         0xFFFD, nullptr, &status);
    if (U_FAILURE(status)) throw std::runtime_error("UTF-8 to UTF-16 conversion failed");
    out.resize(static_cast<size_t>(out_len));
    return out;
}

inline std::u16string fold_case_utf16(std::u16string_view input) {
    if (input.empty()) return {};
    int32_t out_len = static_cast<int32_t>(input.size());
    std::u16string out(static_cast<size_t>(out_len), u'\0');
    UErrorCode status = U_ZERO_ERROR;
    out_len = u_strFoldCase(reinterpret_cast<UChar*>(out.data()), out_len,
                            reinterpret_cast<const UChar*>(input.data()),
                            static_cast<int32_t>(input.size()), U_FOLD_CASE_DEFAULT, &status);
    if (status == U_BUFFER_OVERFLOW_ERROR) {
        out.resize(static_cast<size_t>(out_len));
        status = U_ZERO_ERROR;
        out_len = u_strFoldCase(reinterpret_cast<UChar*>(out.data()), out_len,
                                reinterpret_cast<const UChar*>(input.data()),
                                static_cast<int32_t>(input.size()), U_FOLD_CASE_DEFAULT, &status);
    }
    if (U_FAILURE(status)) throw std::runtime_error("Unicode case folding failed");
    out.resize(static_cast<size_t>(out_len));
    return out;
}

inline std::u16string normalize_nfd_utf16(std::u16string_view input) {
    if (input.empty()) return {};
    UErrorCode status = U_ZERO_ERROR;
    const UNormalizer2* normalizer = unorm2_getNFDInstance(&status);
    if (U_FAILURE(status) || !normalizer) throw std::runtime_error("Unicode normalization unavailable");
    int32_t out_len = static_cast<int32_t>(input.size());
    std::u16string out(static_cast<size_t>(out_len), u'\0');
    status = U_ZERO_ERROR;
    out_len = unorm2_normalize(normalizer, reinterpret_cast<const UChar*>(input.data()),
                               static_cast<int32_t>(input.size()),
                               reinterpret_cast<UChar*>(out.data()), out_len, &status);
    if (status == U_BUFFER_OVERFLOW_ERROR) {
        out.resize(static_cast<size_t>(out_len));
        status = U_ZERO_ERROR;
        out_len = unorm2_normalize(normalizer, reinterpret_cast<const UChar*>(input.data()),
                                   static_cast<int32_t>(input.size()),
                                   reinterpret_cast<UChar*>(out.data()), out_len, &status);
    }
    if (U_FAILURE(status)) throw std::runtime_error("Unicode normalization failed");
    out.resize(static_cast<size_t>(out_len));
    return out;
}

} // namespace kova::ui::icu_detail
