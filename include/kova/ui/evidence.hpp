#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kova::ui {

struct Srgb8 {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    bool operator==(const Srgb8&) const = default;
};

struct LabColor {
    double l = 0;
    double a = 0;
    double b = 0;
};

// Converts one opaque sRGB color using the D65 white point.
[[nodiscard]] LabColor srgb_to_lab(Srgb8 color) noexcept;

// CIEDE2000 color difference. Inputs are CIE L*a*b* under the same white point.
// Returns NaN if either color has a non-finite component.
[[nodiscard]] double ciede2000(const LabColor& first, const LabColor& second) noexcept;

struct SrgbSample {
    uint16_t r = 0;
    uint16_t g = 0;
    uint16_t b = 0;
};

struct VisualArtifact {
    std::string id;
    std::string path;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<SrgbSample> pixels;
    uint16_t max_value = 255; // Inclusive upper bound for the stored samples.
};

// Parses an opaque binary PPM (P6) image. Throws std::runtime_error when the
// header or pixel payload is invalid.
[[nodiscard]] VisualArtifact decode_ppm(std::string id, std::string path,
                                        std::span<const std::byte> bytes);

struct DeltaE00Distribution {
    size_t samples = 0;
    double mean = 0;
    double p95 = 0;
    double max = 0;
};

struct DeltaE00Cell {
    size_t reference_index = 0;
    size_t candidate_index = 0;
    DeltaE00Distribution delta_e00;
    bool pass = false;
};

struct DeltaE00Matrix {
    std::string schema = "kova.ui.evidence.deltae00.v1";
    double threshold = 2.0;
    std::vector<VisualArtifact> references;
    std::vector<VisualArtifact> candidates;
    std::vector<DeltaE00Cell> cells; // One cell per pair, in row-major order.
    bool pass = false;
};

// Pixel-wise CIEDE2000 statistics. Images must have equal dimensions.
[[nodiscard]] DeltaE00Distribution compare_visual_artifacts(
    const VisualArtifact& reference, const VisualArtifact& candidate);

// Every reference is compared with every candidate. A cell passes only when
// its worst-pixel delta is at or below threshold.
[[nodiscard]] DeltaE00Matrix compute_deltae00_matrix(
    std::vector<VisualArtifact> references, std::vector<VisualArtifact> candidates,
    double threshold = 2.0);

// Both renderers throw std::invalid_argument for an inconsistent matrix.
[[nodiscard]] std::string serialize_deltae00_matrix_json(const DeltaE00Matrix& matrix);
[[nodiscard]] std::string render_deltae00_matrix_text(const DeltaE00Matrix& matrix);

} // namespace kova::ui
