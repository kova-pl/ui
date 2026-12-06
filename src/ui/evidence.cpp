#include "kova/ui/evidence.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace kova::ui {
namespace {

constexpr double pi = 3.14159265358979323846;
constexpr double radians = pi / 180.0;

double linear_channel(double value) noexcept {
    return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
}

double lab_curve(double value) noexcept {
    constexpr double epsilon = 216.0 / 24389.0;
    constexpr double kappa = 24389.0 / 27.0;
    return value > epsilon ? std::cbrt(value) : (kappa * value + 16.0) / 116.0;
}

double hue_degrees(double b, double a) noexcept {
    if (a == 0 && b == 0) return 0;
    const double angle = std::atan2(b, a) / radians;
    return angle < 0 ? angle + 360 : angle;
}

std::string json_string(std::string_view value) {
    std::string result = "\"";
    constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
        switch (byte) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (byte < 0x20) {
                    result += "\\u00";
                    result += hex[byte >> 4];
                    result += hex[byte & 0x0f];
                } else {
                    result += static_cast<char>(byte);
                }
        }
    }
    result += '"';
    return result;
}

std::string number(double value) {
    std::ostringstream out;
    out.precision(10);
    out << value;
    return out.str();
}

void json_string_member(std::string& out, std::string_view name, std::string_view value) {
    out += "\"";
    out += name;
    out += "\":";
    out += json_string(value);
}

void json_number_member(std::string& out, std::string_view name, double value) {
    out += "\"";
    out += name;
    out += "\":";
    out += number(value);
}

void json_boolean_member(std::string& out, std::string_view name, bool value) {
    out += "\"";
    out += name;
    out += "\":";
    out += value ? "true" : "false";
}

struct Tokens {
    std::string_view bytes;
    size_t offset = 0;

    std::string_view next() {
        for (;;) {
            while (offset < bytes.size() && std::isspace(static_cast<unsigned char>(bytes[offset])))
                ++offset;
            if (offset >= bytes.size()) throw std::runtime_error("truncated PPM header");
            if (bytes[offset] != '#') break;
            const auto newline = bytes.find('\n', offset);
            if (newline == bytes.npos) throw std::runtime_error("truncated PPM comment");
            offset = newline + 1;
        }
        const auto start = offset;
        while (offset < bytes.size() && !std::isspace(static_cast<unsigned char>(bytes[offset])))
            ++offset;
        return bytes.substr(start, offset - start);
    }
};

uint32_t parse_ppm_number(std::string_view token, std::string_view field) {
    uint32_t value = 0;
    const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() || value == 0)
        throw std::runtime_error("invalid PPM " + std::string(field));
    return value;
}

size_t reserve_capacity(size_t value) {
    constexpr size_t max_pixels = size_t{1} << 28;
    if (value > max_pixels) throw std::runtime_error("PPM image is too large");
    return value;
}

LabColor sample_to_lab(SrgbSample color, double max_value) noexcept {
    const double r = linear_channel(color.r / max_value);
    const double g = linear_channel(color.g / max_value);
    const double b = linear_channel(color.b / max_value);
    const double x = (0.4124564 * r + 0.3575761 * g + 0.1804375 * b) / 0.95047;
    const double y = 0.2126729 * r + 0.7151522 * g + 0.0721750 * b;
    const double z = (0.0193339 * r + 0.1191920 * g + 0.9503041 * b) / 1.08883;
    const double fx = lab_curve(x);
    const double fy = lab_curve(y);
    const double fz = lab_curve(z);
    return {116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz)};
}

bool finite_lab(const LabColor& color) noexcept {
    return std::isfinite(color.l) && std::isfinite(color.a) && std::isfinite(color.b);
}

void validate_matrix(const DeltaE00Matrix& matrix) {
    const auto rows = matrix.references.size();
    const auto columns = matrix.candidates.size();
    if ((columns != 0 && rows > std::numeric_limits<size_t>::max() / columns) ||
        matrix.cells.size() != rows * columns)
        throw std::invalid_argument("delta E matrix cell count does not match its dimensions");

    for (size_t row = 0; row < rows; ++row) {
        for (size_t column = 0; column < columns; ++column) {
            const auto& cell = matrix.cells[row * columns + column];
            if (cell.reference_index != row || cell.candidate_index != column)
                throw std::invalid_argument("delta E matrix cell indices are out of order");
            const auto& reference = matrix.references[row];
            const auto& candidate = matrix.candidates[column];
            if (reference.width != candidate.width || reference.height != candidate.height)
                throw std::invalid_argument("delta E matrix artifact dimensions do not match");
        }
    }
}

} // namespace

LabColor srgb_to_lab(Srgb8 color) noexcept {
    return sample_to_lab({color.r, color.g, color.b}, 255.0);
}

double ciede2000(const LabColor& first, const LabColor& second) noexcept {
    if (!finite_lab(first) || !finite_lab(second))
        return std::numeric_limits<double>::quiet_NaN();

    const double c1 = std::hypot(first.a, first.b);
    const double c2 = std::hypot(second.a, second.b);
    const double c_mean = (c1 + c2) / 2.0;
    const double c_mean_7 = std::pow(c_mean, 7);
    const double g = 0.5 * (1.0 - std::sqrt(c_mean_7 / (c_mean_7 + std::pow(25.0, 7))));
    const double a1 = (1.0 + g) * first.a;
    const double a2 = (1.0 + g) * second.a;
    const double c1_prime = std::hypot(a1, first.b);
    const double c2_prime = std::hypot(a2, second.b);
    const double h1_prime = hue_degrees(first.b, a1);
    const double h2_prime = hue_degrees(second.b, a2);

    const double delta_l = second.l - first.l;
    const double delta_c = c2_prime - c1_prime;
    double delta_h_angle = 0;
    if (c1_prime * c2_prime != 0) {
        delta_h_angle = h2_prime - h1_prime;
        if (delta_h_angle > 180) delta_h_angle -= 360;
        else if (delta_h_angle < -180) delta_h_angle += 360;
    }
    const double delta_h = 2 * std::sqrt(c1_prime * c2_prime) *
        std::sin(delta_h_angle * radians / 2.0);

    const double l_mean = (first.l + second.l) / 2.0;
    const double c_prime_mean = (c1_prime + c2_prime) / 2.0;
    double h_prime_mean = h1_prime + h2_prime;
    if (c1_prime * c2_prime != 0) {
        if (std::abs(h1_prime - h2_prime) <= 180) h_prime_mean = (h1_prime + h2_prime) / 2.0;
        else if (h1_prime + h2_prime < 360) h_prime_mean = (h1_prime + h2_prime + 360) / 2.0;
        else h_prime_mean = (h1_prime + h2_prime - 360) / 2.0;
    }

    const double t = 1.0 - 0.17 * std::cos((h_prime_mean - 30) * radians) +
        0.24 * std::cos(2 * h_prime_mean * radians) +
        0.32 * std::cos((3 * h_prime_mean + 6) * radians) -
        0.20 * std::cos((4 * h_prime_mean - 63) * radians);
    const double delta_theta = 30.0 * std::exp(
        -std::pow((h_prime_mean - 275.0) / 25.0, 2.0));
    const double c_prime_mean_7 = std::pow(c_prime_mean, 7);
    const double r_c = 2.0 * std::sqrt(
        c_prime_mean_7 / (c_prime_mean_7 + std::pow(25.0, 7)));
    const double l_offset = std::pow(l_mean - 50.0, 2.0);
    const double s_l = 1.0 + 0.015 * l_offset / std::sqrt(20.0 + l_offset);
    const double s_c = 1.0 + 0.045 * c_prime_mean;
    const double s_h = 1.0 + 0.015 * c_prime_mean * t;
    const double r_t = -std::sin(2 * delta_theta * radians) * r_c;
    const double l_term = delta_l / s_l;
    const double c_term = delta_c / s_c;
    const double h_term = delta_h / s_h;
    const double radicand = l_term * l_term + c_term * c_term + h_term * h_term +
        r_t * c_term * h_term;
    return std::sqrt(std::isfinite(radicand) ? std::max(0.0, radicand) : radicand);
}

VisualArtifact decode_ppm(std::string id, std::string path, std::span<const std::byte> bytes) {
    const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    Tokens tokens{text};
    if (tokens.next() != "P6") throw std::runtime_error("only binary PPM (P6) is supported");
    const auto width = parse_ppm_number(tokens.next(), "width");
    const auto height = parse_ppm_number(tokens.next(), "height");
    const auto max_value = parse_ppm_number(tokens.next(), "max value");
    if (max_value > 65535) throw std::runtime_error("PPM max value exceeds 65535");
    if (tokens.offset >= text.size()) throw std::runtime_error("truncated PPM pixel payload");
    if (text[tokens.offset] == '\r' && tokens.offset + 1 < text.size() &&
        text[tokens.offset + 1] == '\n') {
        tokens.offset += 2;
    } else {
        ++tokens.offset;
    }

    const auto pixel_count = reserve_capacity(static_cast<size_t>(width) * height);
    const size_t bytes_per_sample = max_value > 255 ? 2 : 1;
    const size_t payload = pixel_count * 3 * bytes_per_sample;
    if (payload > text.size() - tokens.offset)
        throw std::runtime_error("truncated PPM pixel payload");
    if (payload != text.size() - tokens.offset)
        throw std::runtime_error("unexpected trailing bytes in PPM payload");

    VisualArtifact artifact{std::move(id), std::move(path), width, height, {},
                            static_cast<uint16_t>(max_value)};
    artifact.pixels.reserve(pixel_count);
    const auto* cursor = bytes.data() + tokens.offset;
    const auto sample = [&](size_t index) -> uint16_t {
        const uint16_t value = bytes_per_sample == 1
            ? static_cast<uint8_t>(cursor[index])
            : (static_cast<uint8_t>(cursor[index * 2]) << 8) |
                static_cast<uint8_t>(cursor[index * 2 + 1]);
        if (value > max_value) throw std::runtime_error("PPM sample exceeds max value");
        return value;
    };
    for (size_t pixel = 0; pixel < pixel_count; ++pixel) {
        const size_t channel = pixel * 3;
        artifact.pixels.push_back({sample(channel), sample(channel + 1), sample(channel + 2)});
    }
    return artifact;
}

DeltaE00Distribution compare_visual_artifacts(
    const VisualArtifact& reference, const VisualArtifact& candidate) {
    if (reference.width != candidate.width || reference.height != candidate.height)
        throw std::invalid_argument("visual artifact dimensions do not match");
    if (reference.pixels.size() != candidate.pixels.size())
        throw std::invalid_argument("visual artifact pixel counts do not match");
    if (reference.pixels.empty()) throw std::invalid_argument("visual artifact is empty");
    if (reference.max_value == 0 || candidate.max_value == 0)
        throw std::invalid_argument("visual artifact max value must be positive");

    std::vector<double> deltas;
    deltas.reserve(reference.pixels.size());
    double total = 0;
    for (size_t i = 0; i < reference.pixels.size(); ++i) {
        const double delta = ciede2000(sample_to_lab(reference.pixels[i], reference.max_value),
                                      sample_to_lab(candidate.pixels[i], candidate.max_value));
        deltas.push_back(delta);
        total += delta;
    }
    std::ranges::sort(deltas);
    const size_t p95_index = static_cast<size_t>(
        std::ceil(0.95 * static_cast<double>(deltas.size())) - 1.0);
    return {
        .samples = deltas.size(),
        .mean = total / static_cast<double>(deltas.size()),
        .p95 = deltas[std::min(p95_index, deltas.size() - 1)],
        .max = deltas.back(),
    };
}

DeltaE00Matrix compute_deltae00_matrix(
    std::vector<VisualArtifact> references, std::vector<VisualArtifact> candidates,
    double threshold) {
    if (references.empty()) throw std::invalid_argument("at least one reference is required");
    if (candidates.empty()) throw std::invalid_argument("at least one candidate is required");
    if (!std::isfinite(threshold) || threshold < 0)
        throw std::invalid_argument("delta E threshold must be finite and nonnegative");
    DeltaE00Matrix matrix;
    matrix.threshold = threshold;
    matrix.references = std::move(references);
    matrix.candidates = std::move(candidates);
    matrix.cells.reserve(matrix.references.size() * matrix.candidates.size());
    matrix.pass = true;
    for (size_t row = 0; row < matrix.references.size(); ++row) {
        for (size_t column = 0; column < matrix.candidates.size(); ++column) {
            auto delta = compare_visual_artifacts(matrix.references[row],
                                                  matrix.candidates[column]);
            const bool pass = delta.max <= threshold;
            matrix.pass &= pass;
            matrix.cells.push_back({row, column, std::move(delta), pass});
        }
    }
    return matrix;
}

std::string serialize_deltae00_matrix_json(const DeltaE00Matrix& matrix) {
    validate_matrix(matrix);
    std::string out = "{";
    json_string_member(out, "schema", matrix.schema);
    out += ',';
    json_string_member(out, "metric", "CIEDE2000");
    out += ',';
    json_number_member(out, "threshold", matrix.threshold);
    out += ",\"references\":[";
    for (size_t i = 0; i < matrix.references.size(); ++i) {
        if (i) out += ',';
        const auto& reference = matrix.references[i];
        out += '{';
        json_string_member(out, "id", reference.id);
        out += ',';
        json_string_member(out, "path", reference.path);
        out += ",\"width\":" + std::to_string(reference.width);
        out += ",\"height\":" + std::to_string(reference.height);
        out += '}';
    }
    out += "],\"candidates\":[";
    for (size_t i = 0; i < matrix.candidates.size(); ++i) {
        if (i) out += ',';
        const auto& candidate = matrix.candidates[i];
        out += '{';
        json_string_member(out, "id", candidate.id);
        out += ',';
        json_string_member(out, "path", candidate.path);
        out += ",\"width\":" + std::to_string(candidate.width);
        out += ",\"height\":" + std::to_string(candidate.height);
        out += '}';
    }
    out += "],\"matrix\":[";
    for (size_t row = 0; row < matrix.references.size(); ++row) {
        if (row) out += ',';
        out += '[';
        for (size_t column = 0; column < matrix.candidates.size(); ++column) {
            if (column) out += ',';
            const auto& cell = matrix.cells[row * matrix.candidates.size() + column];
            out += '{';
            json_string_member(out, "reference", matrix.references[row].id);
            out += ',';
            json_string_member(out, "candidate", matrix.candidates[column].id);
            out += ',';
            json_number_member(out, "mean_delta_e00", cell.delta_e00.mean);
            out += ',';
            json_number_member(out, "p95_delta_e00", cell.delta_e00.p95);
            out += ',';
            json_number_member(out, "max_delta_e00", cell.delta_e00.max);
            out += ",\"samples\":" + std::to_string(cell.delta_e00.samples);
            out += ',';
            json_boolean_member(out, "pass", cell.pass);
            out += '}';
        }
        out += ']';
    }
    out += "],";
    json_boolean_member(out, "pass", matrix.pass);
    out += '}';
    return out;
}

std::string render_deltae00_matrix_text(const DeltaE00Matrix& matrix) {
    validate_matrix(matrix);
    std::ostringstream out;
    out.precision(6);
    out << "CIEDE2000 matrix (threshold max delta E00 <= " << matrix.threshold << ")\n";
    out << "reference \\ candidate";
    for (const auto& candidate : matrix.candidates) out << '\t' << candidate.id;
    out << '\n';
    for (size_t row = 0; row < matrix.references.size(); ++row) {
        out << matrix.references[row].id;
        for (size_t column = 0; column < matrix.candidates.size(); ++column) {
            const auto& cell = matrix.cells[row * matrix.candidates.size() + column];
            out << '\t' << (cell.pass ? "PASS " : "FAIL ") << cell.delta_e00.mean
                << " (p95 " << cell.delta_e00.p95 << ", max " << cell.delta_e00.max << ')';
        }
        out << '\n';
    }
    out << "result: " << (matrix.pass ? "PASS" : "FAIL") << '\n';
    return out.str();
}

} // namespace kova::ui
