#pragma once

#include "../../../third_party/yyjson/yyjson.h"

#include <charconv>
#include <cctype>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(__ANDROID__)
#include <cerrno>
#include <cmath>
#include <locale.h>
#include <stdlib.h>
#include <type_traits>
#endif

namespace kova::sema {

struct Json {
    struct Number { std::string_view text; };
    using Object = std::map<std::string, Json, std::less<>>;
    using Array = std::vector<Json>;
    std::variant<std::monostate, bool, Number, std::string, Object, Array> value;
    std::string_view source;

    const Json& at(std::string_view key) const {
        if (const auto* object = std::get_if<Object>(&value)) {
            if (auto it = object->find(key); it != object->end()) return it->second;
        }
        static const Json empty;
        return empty;
    }

    std::string text(std::string fallback = {}) const {
        if (const auto* str = std::get_if<std::string>(&value)) return *str;
        return fallback;
    }

    bool flag() const {
        if (const auto* result = std::get_if<bool>(&value)) return *result;
        return false;
    }

    template<class T> std::optional<T> number() const {
        const auto* number = std::get_if<Number>(&value);
        if (!number) return {};
        T result{};
        const auto begin = number->text.data();
        const auto end = begin + number->text.size();
#if defined(__ANDROID__)
        // NDK r27/r28 libc++ ships only the integer from_chars overloads.
        if constexpr (std::is_floating_point_v<T> &&
                      !requires { std::from_chars(begin, end, result); }) {
            static const auto numeric_locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
            if (!numeric_locale) return {};
            const std::string text(number->text);
            char* parsed_end = nullptr;
            errno = 0;
            if constexpr (std::is_same_v<T, float>)
                result = strtof_l(text.c_str(), &parsed_end, numeric_locale);
            else if constexpr (std::is_same_v<T, double>)
                result = strtod_l(text.c_str(), &parsed_end, numeric_locale);
            else
                result = strtold_l(text.c_str(), &parsed_end, numeric_locale);
            if (!text.empty() && parsed_end == text.c_str() + text.size() &&
                std::isfinite(result) && (errno != ERANGE || result != 0))
                return result;
        } else
#endif
        {
            const auto parsed = std::from_chars(begin, end, result);
            if (parsed.ec == std::errc{} && parsed.ptr == end) return result;
        }
        return {};
    }

    const Array& items() const {
        if (const auto* array = std::get_if<Array>(&value)) return *array;
        static const Array empty;
        return empty;
    }
};

// RFC 8259 JSON reader backed by yyjson (SIMD-accelerated parsing, UTF-8 & surrogate
// validation) while preserving exact zero-copy `source` and `Number.text` slices into `text`.
class JsonReader {
public:
    explicit JsonReader(std::string_view text) : text_(text) {}

    Json read() {
        if (text_.empty()) fail("missing value");
        yyjson_read_err err{};
        // yyjson requires non-null mutable/const buffer; yyjson_read_opts does not mutate input
        // unless YYJSON_READ_INSITU is passed.
        std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)> doc(
            yyjson_read_opts(const_cast<char*>(text_.data()), text_.size(),
                             YYJSON_READ_NUMBER_AS_RAW, nullptr, &err),
            &yyjson_doc_free);
        if (!doc) fail(err.msg ? err.msg : "invalid JSON");
        yyjson_val* root = yyjson_doc_get_root(doc.get());
        if (!root) fail("missing value");
        auto converted = materialize(root, 0);
        skip_ws();
        if (pos_ != text_.size()) fail("trailing content");
        return converted;
    }

private:
    std::string_view text_;
    size_t pos_ = 0;

    [[noreturn]] static void fail(std::string_view message) {
        throw std::runtime_error(std::string(message));
    }

    void skip_ws() noexcept {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
            else break;
        }
    }

    void advance_string_span() {
        // Input is already validated by yyjson; scan past closing unescaped quote.
        ++pos_;
        while (pos_ < text_.size()) {
            const char ch = text_[pos_++];
            if (ch == '"') return;
            if (ch == '\\' && pos_ < text_.size()) ++pos_;
        }
    }

    Json materialize(yyjson_val* val, unsigned depth) {
        if (depth > 128) fail("missing value or excessive nesting");
        skip_ws();
        const size_t start = pos_;
        Json result;

        if (yyjson_is_str(val)) {
            advance_string_span();
            result.value = std::string(yyjson_get_str(val), yyjson_get_len(val));
        } else if (yyjson_is_obj(val)) {
            ++pos_; // '{'
            Json::Object object;
            size_t idx = 0, max = 0;
            yyjson_val *k = nullptr, *v = nullptr;
            yyjson_obj_foreach(val, idx, max, k, v) {
                skip_ws();
                advance_string_span();
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == ':') ++pos_;
                std::string key(yyjson_get_str(k), yyjson_get_len(k));
                auto child = materialize(v, depth + 1);
                if (!object.emplace(std::move(key), std::move(child)).second) {
                    fail("duplicate object key");
                }
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == ',') ++pos_;
            }
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == '}') ++pos_;
            result.value = std::move(object);
        } else if (yyjson_is_arr(val)) {
            ++pos_; // '['
            Json::Array array;
            array.reserve(yyjson_arr_size(val));
            size_t idx = 0, max = 0;
            yyjson_val* elem = nullptr;
            yyjson_arr_foreach(val, idx, max, elem) {
                array.push_back(materialize(elem, depth + 1));
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == ',') ++pos_;
            }
            skip_ws();
            if (pos_ < text_.size() && text_[pos_] == ']') ++pos_;
            result.value = std::move(array);
        } else if (yyjson_is_bool(val)) {
            const bool b = yyjson_get_bool(val);
            pos_ += b ? 4 : 5;
            result.value = b;
        } else if (yyjson_is_null(val)) {
            pos_ += 4;
        } else if (yyjson_is_raw(val)) {
            const size_t len = yyjson_get_len(val);
            pos_ += len;
            result.value = Json::Number{text_.substr(start, len)};
        } else {
            fail("unsupported JSON value");
        }
        result.source = text_.substr(start, pos_ - start);
        return result;
    }
};

}  // namespace kova::sema

namespace kova::common {
using sema::Json;
using sema::JsonReader;
}  // namespace kova::common
