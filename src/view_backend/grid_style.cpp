#include "kova/view_backend/grid_style.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>

namespace kova::view_backend {
namespace {

constexpr std::string_view whitespace = " \t\r\n\f";

std::string_view trim(std::string_view text) {
    const auto start = text.find_first_not_of(whitespace);
    if (start == text.npos) return {};
    return text.substr(start, text.find_last_not_of(whitespace) - start + 1);
}

std::optional<uint16_t> grid_line(std::string_view text) {
    uint16_t value = 0;
    if (text.empty()) return {};
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0) return {};
    return value;
}

std::optional<uint16_t> grid_span(std::string_view text) {
    if (!text.starts_with("span") || text.size() < 5 || whitespace.find(text[4]) == text.npos) return {};
    return grid_line(trim(text.substr(5)));
}

} // namespace

bool parse_grid_tracks(std::string_view text, std::vector<GridTrack>* tracks) {
    std::vector<GridTrack> parsed;
    text = trim(text);
    if (text == "none") text = {};
    for (size_t count = 0; !text.empty(); ++count) {
        if (count == UINT16_MAX) return false;
        const auto split = text.find_first_of(whitespace);
        auto token = text.substr(0, split);
        GridTrack track;
        if (token != "auto") {
            if (token.ends_with("fr")) track.unit = GridUnit::Fr;
            else if (token.ends_with("px") || token == "0") track.unit = GridUnit::Px;
            else return false;
            if (token != "0") token.remove_suffix(2);
            if (token.empty()) return false;
            const auto end = token.data() + token.size();
            const auto number = std::from_chars(token.data(), end, track.value);
            if (number.ec != std::errc{} || number.ptr != end || !std::isfinite(track.value) ||
                track.value < 0 || (track.unit == GridUnit::Fr && track.value == 0)) return false;
        }
        if (tracks) parsed.push_back(track);
        text = split == text.npos ? std::string_view{} : trim(text.substr(split + 1));
    }
    if (tracks) *tracks = std::move(parsed);
    return true;
}

std::optional<GridPlacement> parse_grid_placement(std::string_view text) {
    text = trim(text);
    if (text.empty() || text == "auto") return GridPlacement{};
    if (const auto span = grid_span(text)) return GridPlacement{0, *span};
    const auto divider = text.find('/');
    const auto before = trim(text.substr(0, divider));
    const auto start = grid_line(before);
    if (divider == text.npos) return start ? std::optional{GridPlacement{*start, 1}} : std::nullopt;

    const auto after = trim(text.substr(divider + 1));
    if (const auto span = grid_span(after); span && (start || before == "auto"))
        return GridPlacement{start.value_or(0), *span};
    if (const auto end = grid_line(after); start && end) {
        return GridPlacement{std::min(*start, *end), static_cast<uint16_t>(std::max(1, std::abs(*end - *start)))};
    }
    return {};
}

} // namespace kova::view_backend
