#include "kova/ui/evidence.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace {

namespace fs = std::filesystem;

void check(bool condition, std::string_view message = "check failed",
           const std::source_location location = std::source_location::current()) {
    if (condition) return;
    std::cerr << location.file_name() << ':' << location.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
}

void close_to(double actual, double expected, double tolerance, std::string_view message) {
    check(std::abs(actual - expected) <= tolerance,
          std::string(message) + ": expected " + std::to_string(expected) + ", got " +
              std::to_string(actual));
}

class TempDirectory {
public:
    TempDirectory() {
        const auto stamp = std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count());
        root = fs::temp_directory_path() / ("kova-evidence-" + stamp);
        check(fs::create_directories(root), "failed to create evidence fixture directory");
    }
    ~TempDirectory() {
        std::error_code error;
        fs::remove_all(root, error);
    }
    fs::path root;
};

std::vector<std::byte> ppm(uint32_t width, uint32_t height,
                           std::span<const kova::ui::Srgb8> colors) {
    std::string header = "P6\n" + std::to_string(width) + " " + std::to_string(height) + "\n255\n";
    std::vector<std::byte> bytes;
    for (const char value : header) bytes.push_back(static_cast<std::byte>(value));
    for (const auto color : colors) {
        bytes.push_back(static_cast<std::byte>(color.r));
        bytes.push_back(static_cast<std::byte>(color.g));
        bytes.push_back(static_cast<std::byte>(color.b));
    }
    return bytes;
}

std::vector<std::byte> ppm(uint32_t width, uint32_t height,
                           std::initializer_list<kova::ui::Srgb8> colors) {
    return ppm(width, height, std::span<const kova::ui::Srgb8>(colors.begin(), colors.size()));
}

std::span<const std::byte> span(const std::vector<std::byte>& bytes) {
    return {bytes.data(), bytes.size()};
}

void write_bytes(const fs::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    check(bool(out), "failed to write evidence fixture");
}

int run_process(const fs::path& program, const std::vector<std::string>& args,
                std::string& output) {
    std::string command = "\"" + program.string() + "\"";
    for (const auto& arg : args) command += " \"" + arg + "\"";
    command += " 2>&1";
#ifdef _WIN32
    FILE* pipe = _popen(command.c_str(), "r");
#else
    FILE* pipe = popen(command.c_str(), "r");
#endif
    check(pipe != nullptr, "failed to launch evidence CLI");
    std::array<char, 4096> buffer{};
    while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), pipe))
        output += buffer.data();
#ifdef _WIN32
    return _pclose(pipe);
#else
    const int status = pclose(pipe);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

void test_ciede2000_reference_pairs() {
    using kova::ui::LabColor;
    close_to(kova::ui::ciede2000({50, 2.6772, -79.7751}, {50, 0, -82.7485}),
             2.0425, 0.0002, "Sharma pair 1");
    close_to(kova::ui::ciede2000({50, 3.1571, -77.2803}, {50, 0, -82.7485}),
             2.8615, 0.0002, "Sharma pair 2");
    close_to(kova::ui::ciede2000({50, 2.8361, -74.0200}, {50, 0, -82.7485}),
             3.4412, 0.0002, "Sharma pair 3");
    close_to(kova::ui::ciede2000({50, 0, 0}, {50, 0, 0}), 0, 1e-12, "identity");
    const auto white = kova::ui::srgb_to_lab({255, 255, 255});
    close_to(white.l, 100.0, 0.02, "white lightness");
    close_to(white.a, 0.0, 0.02, "white a");
    close_to(white.b, 0.0, 0.02, "white b");
    const LabColor neutral{50, 0, 0};
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    check(std::isnan(kova::ui::ciede2000({nan, 0, 0}, neutral)));
    check(std::isnan(kova::ui::ciede2000(neutral, {50, inf, 0})));
    check(std::isnan(kova::ui::ciede2000({50, 0, -inf}, neutral)));
}

void test_ppm_sample_ranges() {
    using namespace kova::ui;
    const auto decode = [](std::string_view bytes) {
        return decode_ppm("pixel", "pixel.ppm", std::as_bytes(std::span(bytes)));
    };
    using namespace std::string_view_literals;
    const auto low_max = decode("P6\n1 1\n15\n\x0f\x08\x01"sv);
    const auto full_byte = decode("P6\n1 1\n255\n\xff\x88\x11"sv);
    const auto high_max = decode("P6\n1 1\n60000\n\xea\x60\x7d\x00\x0f\xa0"sv);
    const auto adjacent = decode("P6\n1 1\n60000\n\xea\x60\x7d\x01\x0f\xa0"sv);
    close_to(compare_visual_artifacts(low_max, full_byte).max, 0, 1e-12, "8-bit scaling");
    close_to(compare_visual_artifacts(low_max, high_max).max, 0, 1e-12, "16-bit scaling");
    check(compare_visual_artifacts(high_max, adjacent).max > 0, "lost 16-bit precision");

    for (const auto bytes : {"P6\n1 1\n15\n\x00\x00\x10"sv,
                             "P6\n1 1\n256\n\x00\x00\x00\x00\x01\x01"sv}) {
        try {
            (void)decode(bytes);
            check(false, "accepted a PPM sample above maxval");
        } catch (const std::runtime_error&) {}
    }
}

void test_ppm_and_matrix() {
    using namespace kova::ui;
    std::vector<Srgb8> colors(21, {32, 64, 96});
    auto shifted_colors = colors;
    shifted_colors.back() = {255, 255, 255};
    const auto reference_bytes = ppm(21, 1, colors);
    const auto candidate_bytes = ppm(21, 1, colors);
    const auto shifted_bytes = ppm(21, 1, shifted_colors);
    const auto reference = decode_ppm("reference", "reference.ppm", span(reference_bytes));
    const auto candidate = decode_ppm("candidate", "candidate.ppm", span(candidate_bytes));
    const auto shifted = decode_ppm("shifted", "shifted.ppm", span(shifted_bytes));
    const auto same = compare_visual_artifacts(reference, candidate);
    check(same.samples == 21 && same.mean == 0 && same.p95 == 0 && same.max == 0,
          "identical images must have zero delta E00");
    const auto different = compare_visual_artifacts(reference, shifted);
    check(different.max > different.p95 && different.p95 == 0,
          "one changed pixel must affect max and not p95");

    const auto matrix = compute_deltae00_matrix({reference}, {candidate, shifted}, 0);
    check(matrix.references.size() == 1 && matrix.candidates.size() == 2 &&
              matrix.cells.size() == 2 && matrix.cells[0].pass && !matrix.cells[1].pass &&
              !matrix.pass, "matrix pass state");
    const auto json = serialize_deltae00_matrix_json(matrix);
    check(json.find("\"schema\":\"kova.ui.evidence.deltae00.v1\"") != std::string::npos &&
              json.find("\"metric\":\"CIEDE2000\"") != std::string::npos &&
              json.find("\"max_delta_e00\":") != std::string::npos &&
              json.find("\"pass\":false") != std::string::npos, json);
    check(render_deltae00_matrix_text(matrix).find("result: FAIL") != std::string::npos,
          "text matrix result");

    for (const auto render : {serialize_deltae00_matrix_json, render_deltae00_matrix_text}) {
        auto malformed = matrix;
        malformed.cells.pop_back();
        try {
            (void)render(malformed);
            check(false, "accepted a matrix with a missing cell");
        } catch (const std::invalid_argument&) {}
        malformed = matrix;
        malformed.cells.push_back(matrix.cells.back());
        try {
            (void)render(malformed);
            check(false, "accepted a matrix with an extra cell");
        } catch (const std::invalid_argument&) {}
        malformed = matrix;
        malformed.cells.back().candidate_index = 0;
        try {
            (void)render(malformed);
            check(false, "accepted a matrix with a misplaced cell");
        } catch (const std::invalid_argument&) {}
        malformed = matrix;
        ++malformed.candidates.back().width;
        try {
            (void)render(malformed);
            check(false, "accepted a matrix with mismatched artifact dimensions");
        } catch (const std::invalid_argument&) {}
    }
}

void test_cli(const fs::path& tool) {
    TempDirectory temp;
    const auto reference = temp.root / "reference.ppm";
    const auto same = temp.root / "same.ppm";
    const auto shifted = temp.root / "shifted.ppm";
    write_bytes(reference, ppm(2, 2, {{16, 32, 48}, {64, 80, 96},
                                      {112, 128, 144}, {160, 176, 192}}));
    write_bytes(same, ppm(2, 2, {{16, 32, 48}, {64, 80, 96},
                                  {112, 128, 144}, {160, 176, 192}}));
    write_bytes(shifted, ppm(2, 2, {{16, 32, 48}, {64, 80, 96},
                                    {112, 128, 144}, {255, 255, 255}}));

    std::string output;
    const auto passing = run_process(tool, {"evidence", reference.string(), same.string(),
                                            "--format=json"}, output);
    check(passing == 0, "identical evidence CLI should pass: " + output);
    check(output.find("\"matrix\":[[") != std::string::npos &&
              output.find("\"pass\":true") != std::string::npos, output);

    output.clear();
    const auto shifted_run = run_process(tool, {"evidence", "--reference=ref=" + reference.string(),
                                                "--candidate=changed=" + shifted.string(),
                                                "--threshold=1", "--format=json"}, output);
    check(shifted_run == 1, "shifted evidence CLI should fail: " + output);
    check(output.find("\"mean_delta_e00\":") != std::string::npos &&
              output.find("\"candidate\":\"changed\"") != std::string::npos, output);
}

} // namespace

int main(int argc, char** argv) {
    try {
        test_ciede2000_reference_pairs();
        test_ppm_sample_ranges();
        test_ppm_and_matrix();
        if (argc == 2) test_cli(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
