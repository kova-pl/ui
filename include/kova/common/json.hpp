#pragma once

#include "../../../third_party/yyjson/yyjson.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

#if defined(__ANDROID__)
#include <cerrno>
#include <cmath>
#include <locale.h>
#include <stdlib.h>
#include <type_traits>
#endif

namespace kova::sema {

// Zero-copy JSON value view backed directly by a reference-counted yyjson_doc.
// Eliminates eager std::map / std::vector / std::string materialization while
// preserving RFC 8259 validation, duplicate-key rejection, depth bounds, and
// exact raw number slices.
class Json {
public:
    struct Doc {
        yyjson_doc* doc = nullptr;
        explicit Doc(yyjson_doc* d) noexcept : doc(d) {}
        Doc(const Doc&) = delete;
        Doc& operator=(const Doc&) = delete;
        ~Doc() {
            if (doc) yyjson_doc_free(doc);
        }
    };

    class ArrayView {
    public:
        class Iterator {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = Json;
            using difference_type = std::ptrdiff_t;
            using pointer = void;
            using reference = Json;

            Iterator() = default;
            Iterator(std::shared_ptr<const Doc> doc, yyjson_val* arr) noexcept
                : doc_(std::move(doc)) {
                if (arr && yyjson_arr_iter_init(arr, &iter_)) {
                    cur_ = yyjson_arr_iter_next(&iter_);
                }
            }

            struct ArrowProxy;
            Json operator*() const noexcept;
            ArrowProxy operator->() const noexcept;
            Iterator& operator++() noexcept {
                cur_ = yyjson_arr_iter_next(&iter_);
                return *this;
            }
            Iterator operator++(int) noexcept {
                Iterator copy = *this;
                ++(*this);
                return copy;
            }
            bool operator==(const Iterator& other) const noexcept { return cur_ == other.cur_; }

        private:
            std::shared_ptr<const Doc> doc_;
            yyjson_arr_iter iter_{};
            yyjson_val* cur_ = nullptr;
        };

        ArrayView() = default;
        ArrayView(std::shared_ptr<const Doc> doc, yyjson_val* arr) noexcept
            : doc_(std::move(doc)), arr_(arr) {}

        size_t size() const noexcept { return arr_ ? yyjson_arr_size(arr_) : 0; }
        bool empty() const noexcept { return size() == 0; }

        Json front() const noexcept {
            yyjson_val* v = arr_ ? yyjson_arr_get_first(arr_) : nullptr;
            return v ? Json(doc_, v) : Json{};
        }

        Json back() const noexcept {
            yyjson_val* v = arr_ ? yyjson_arr_get_last(arr_) : nullptr;
            return v ? Json(doc_, v) : Json{};
        }

        Json operator[](size_t index) const noexcept {
            yyjson_val* v = arr_ ? yyjson_arr_get(arr_, index) : nullptr;
            return v ? Json(doc_, v) : Json{};
        }

        Json at(size_t index) const {
            yyjson_val* v = arr_ ? yyjson_arr_get(arr_, index) : nullptr;
            if (!v) throw std::out_of_range("JSON array index out of range");
            return Json(doc_, v);
        }

        Iterator begin() const noexcept { return Iterator(doc_, arr_); }
        Iterator end() const noexcept { return Iterator(); }

    private:
        std::shared_ptr<const Doc> doc_;
        yyjson_val* arr_ = nullptr;
    };

    class ObjectView {
    public:
        class Iterator {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = std::pair<std::string_view, Json>;
            using difference_type = std::ptrdiff_t;
            using pointer = void;
            using reference = std::pair<std::string_view, Json>;

            Iterator() = default;
            Iterator(std::shared_ptr<const Doc> doc, yyjson_val* obj) noexcept
                : doc_(std::move(doc)) {
                if (obj && yyjson_obj_iter_init(obj, &iter_)) {
                    key_ = yyjson_obj_iter_next(&iter_);
                }
            }

            std::pair<std::string_view, Json> operator*() const noexcept {
                yyjson_val* val = yyjson_obj_iter_get_val(key_);
                return {std::string_view(yyjson_get_str(key_), yyjson_get_len(key_)),
                        Json(doc_, val)};
            }
            Iterator& operator++() noexcept {
                key_ = yyjson_obj_iter_next(&iter_);
                return *this;
            }
            Iterator operator++(int) noexcept {
                Iterator copy = *this;
                ++(*this);
                return copy;
            }
            bool operator==(const Iterator& other) const noexcept { return key_ == other.key_; }

        private:
            std::shared_ptr<const Doc> doc_;
            yyjson_obj_iter iter_{};
            yyjson_val* key_ = nullptr;
        };

        ObjectView() = default;
        ObjectView(std::shared_ptr<const Doc> doc, yyjson_val* obj) noexcept
            : doc_(std::move(doc)), obj_(obj) {}

        size_t size() const noexcept { return obj_ ? yyjson_obj_size(obj_) : 0; }
        bool empty() const noexcept { return size() == 0; }

        bool contains(std::string_view key) const noexcept {
            return obj_ && yyjson_obj_getn(obj_, key.data(), key.size()) != nullptr;
        }

        Json at(std::string_view key) const noexcept {
            yyjson_val* v = obj_ ? yyjson_obj_getn(obj_, key.data(), key.size()) : nullptr;
            return v ? Json(doc_, v) : Json{};
        }

        Iterator begin() const noexcept { return Iterator(doc_, obj_); }
        Iterator end() const noexcept { return Iterator(); }

    private:
        std::shared_ptr<const Doc> doc_;
        yyjson_val* obj_ = nullptr;
    };

    using Object = ObjectView;
    using Array = ArrayView;

    Json() = default;
    Json(std::shared_ptr<const Doc> doc, yyjson_val* val) noexcept
        : doc_(std::move(doc)), val_(val) {}

    const yyjson_val* raw_ptr() const noexcept { return val_; }
    yyjson_doc* raw_doc() const noexcept { return doc_ ? doc_->doc : nullptr; }

    bool present() const noexcept { return val_ != nullptr; }
    bool is_null() const noexcept { return !val_ || yyjson_is_null(val_); }
    bool is_bool() const noexcept { return val_ && yyjson_is_bool(val_); }
    bool is_number() const noexcept { return val_ && yyjson_is_raw(val_); }
    bool is_string() const noexcept { return val_ && yyjson_is_str(val_); }
    bool is_array() const noexcept { return val_ && yyjson_is_arr(val_); }
    bool is_object() const noexcept { return val_ && yyjson_is_obj(val_); }

    Json at(std::string_view key) const noexcept {
        if (!is_object()) return {};
        yyjson_val* child = yyjson_obj_getn(val_, key.data(), key.size());
        return child ? Json(doc_, child) : Json{};
    }

    std::string_view text_view() const noexcept {
        if (!is_string()) return {};
        return std::string_view(yyjson_get_str(val_), yyjson_get_len(val_));
    }

    std::string text(std::string fallback = {}) const {
        if (!is_string()) return fallback;
        return std::string(yyjson_get_str(val_), yyjson_get_len(val_));
    }

    bool flag() const noexcept {
        return is_bool() ? yyjson_get_bool(val_) : false;
    }

    std::string_view number_text() const noexcept {
        if (!is_number()) return {};
        return std::string_view(yyjson_get_raw(val_), yyjson_get_len(val_));
    }

    template<class T> std::optional<T> number() const {
        if (!is_number()) return {};
        const auto raw = number_text();
        T result{};
        const auto begin = raw.data();
        const auto end = begin + raw.size();
#if defined(__ANDROID__)
        // NDK r27/r28 libc++ ships only the integer from_chars overloads.
        if constexpr (std::is_floating_point_v<T> &&
                      !requires { std::from_chars(begin, end, result); }) {
            static const auto numeric_locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
            if (!numeric_locale) return {};
            const std::string text(raw);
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

    ArrayView items() const noexcept {
        return is_array() ? ArrayView(doc_, val_) : ArrayView{};
    }

    ObjectView fields() const noexcept {
        return is_object() ? ObjectView(doc_, val_) : ObjectView{};
    }

    // Lazy compact JSON serialization for callers needing raw sub-document wire text.
    std::string raw_json() const {
        if (!val_) return {};
        size_t len = 0;
        char* out = yyjson_val_write_opts(val_, 0, nullptr, &len, nullptr);
        if (!out) return {};
        std::string result(out, len);
        std::free(out);
        return result;
    }

    bool operator==(const Json& other) const noexcept {
        if (val_ == other.val_) return true;
        if (!val_ || !other.val_) return false;
        if (is_null() && other.is_null()) return true;
        if (is_bool() && other.is_bool()) return flag() == other.flag();
        if (is_number() && other.is_number()) return number_text() == other.number_text();
        if (is_string() && other.is_string()) return text_view() == other.text_view();
        if (is_array() && other.is_array()) {
            const auto a = items(), b = other.items();
            if (a.size() != b.size()) return false;
            auto it_a = a.begin(), it_b = b.begin();
            for (; it_a != a.end(); ++it_a, ++it_b) {
                if (!(*it_a == *it_b)) return false;
            }
            return true;
        }
        if (is_object() && other.is_object()) {
            const auto a = fields(), b = other.fields();
            if (a.size() != b.size()) return false;
            for (const auto& [k, v] : a) {
                const auto ov = b.at(k);
                if (!ov.present() || !(v == ov)) return false;
            }
            return true;
        }
        return false;
    }

private:
    std::shared_ptr<const Doc> doc_;
    yyjson_val* val_ = nullptr;
};

// RFC 8259 JSON reader backed by yyjson (SIMD-accelerated parsing, UTF-8 & surrogate
// validation) returning a zero-copy Json view over the yyjson_doc.
struct Json::ArrayView::Iterator::ArrowProxy {
    Json value;
    const Json* operator->() const noexcept { return &value; }
};

inline Json Json::ArrayView::Iterator::operator*() const noexcept {
    return Json(doc_, cur_);
}

inline Json::ArrayView::Iterator::ArrowProxy Json::ArrayView::Iterator::operator->() const noexcept {
    return ArrowProxy{Json(doc_, cur_)};
}

class JsonReader {
public:
    explicit JsonReader(std::string_view text) : text_(text) {}

    Json read() {
        if (text_.empty()) fail("missing value");
        yyjson_read_err err{};
        // yyjson_read_opts does not mutate input unless YYJSON_READ_INSITU is passed;
        // it rejects trailing content by default and copies strings/raw numbers into
        // the owned yyjson_doc pool.
        yyjson_doc* raw_doc = yyjson_read_opts(
            const_cast<char*>(text_.data()), text_.size(),
            YYJSON_READ_NUMBER_AS_RAW, nullptr, &err);
        if (!raw_doc) fail(err.msg ? err.msg : "invalid JSON");
        auto doc = std::make_shared<Json::Doc>(raw_doc);
        yyjson_val* root = yyjson_doc_get_root(raw_doc);
        if (!root) fail("missing value");
        validate(root, 0);
        return Json(std::move(doc), root);
    }

private:
    std::string_view text_;

    [[noreturn]] static void fail(std::string_view message) {
        throw std::runtime_error(std::string(message));
    }

    static void validate(yyjson_val* val, unsigned depth) {
        if (depth > 128) fail("missing value or excessive nesting");
        if (yyjson_is_arr(val)) {
            size_t idx = 0, max = 0;
            yyjson_val* elem = nullptr;
            yyjson_arr_foreach(val, idx, max, elem) {
                validate(elem, depth + 1);
            }
        } else if (yyjson_is_obj(val)) {
            const size_t n = yyjson_obj_size(val);
            if (n <= 16) {
                const char* ptrs[16];
                size_t lens[16];
                size_t seen = 0;
                size_t idx = 0, max = 0;
                yyjson_val *k = nullptr, *v = nullptr;
                yyjson_obj_foreach(val, idx, max, k, v) {
                    const char* p = yyjson_get_str(k);
                    const size_t l = yyjson_get_len(k);
                    for (size_t i = 0; i < seen; ++i) {
                        if (lens[i] == l && (l == 0 || std::memcmp(ptrs[i], p, l) == 0)) {
                            fail("duplicate object key");
                        }
                    }
                    ptrs[seen] = p;
                    lens[seen] = l;
                    ++seen;
                    validate(v, depth + 1);
                }
            } else {
                std::unordered_set<std::string_view> keys;
                keys.reserve(n);
                size_t idx = 0, max = 0;
                yyjson_val *k = nullptr, *v = nullptr;
                yyjson_obj_foreach(val, idx, max, k, v) {
                    if (!keys.emplace(yyjson_get_str(k), yyjson_get_len(k)).second) {
                        fail("duplicate object key");
                    }
                    validate(v, depth + 1);
                }
            }
        }
    }
};

}  // namespace kova::sema

namespace kova::common {
using sema::Json;
using sema::JsonReader;
}  // namespace kova::common

template <>
inline constexpr bool std::ranges::enable_borrowed_range<kova::sema::Json::ArrayView> = true;
template <>
inline constexpr bool std::ranges::enable_borrowed_range<kova::sema::Json::ObjectView> = true;
