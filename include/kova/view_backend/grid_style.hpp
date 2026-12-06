#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace kova::view_backend {

enum class GridUnit : uint8_t { Auto, Px, Fr };

struct GridTrack {
    GridUnit unit = GridUnit::Auto;
    float value = 0;
    static constexpr GridTrack px(float size) noexcept { return {GridUnit::Px, size}; }
    static constexpr GridTrack fr(float weight) noexcept { return {GridUnit::Fr, weight}; }
    bool operator==(const GridTrack&) const = default;
};

struct GridPlacement {
    uint16_t start = 0; // CSS line numbers are one-based. Zero requests auto placement.
    uint16_t span = 1;
    bool operator==(const GridPlacement&) const = default;
};

// Parses the portable, flat subset of the CSS track and placement vocabulary.
[[nodiscard]] bool parse_grid_tracks(std::string_view text, std::vector<GridTrack>* tracks = nullptr);
[[nodiscard]] std::optional<GridPlacement> parse_grid_placement(std::string_view text);

} // namespace kova::view_backend
