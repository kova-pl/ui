#include "ui_evidence.hpp"

#include "kova/ui/evidence.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace kova::ui_tool {
namespace {

namespace fs = std::filesystem;

constexpr auto usage =
    "usage: kova-ui evidence --reference <id=path> --candidate <id=path> "
    "[--threshold=<dE00>] [--format=json|text]\n"
    "       kova-ui evidence <reference.ppm> <candidate.ppm> [--format=json]\n"
    "\n"
    "Each path may be a P6 PPM file or a directory of PPM files. Repeated\n"
    "--reference/--candidate flags form a rectangular matrix. The first\n"
    "positional form is shorthand for one reference and one candidate.\n";

struct Input {
    std::string id;
    fs::path path;
};

std::vector<std::byte> read_bytes(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot open " + path.string());
    const std::vector<char> chars{std::istreambuf_iterator<char>(input), {}};
    if (input.bad()) throw std::runtime_error("cannot read " + path.string());
    std::vector<std::byte> bytes;
    bytes.reserve(chars.size());
    for (const char byte : chars)
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(byte)));
    return bytes;
}

std::string default_id(const fs::path& path) {
    const auto stem = path.stem().string();
    return stem.empty() ? path.string() : stem;
}

Input parse_input(std::string_view value, std::string_view flag) {
    const auto separator = value.find('=');
    if (separator != std::string_view::npos) {
        const auto id = value.substr(0, separator);
        const auto path = value.substr(separator + 1);
        if (id.empty() || path.empty())
            throw std::invalid_argument(std::string(flag) + " expects <id=path>");
        return {std::string(id), fs::path(path)};
    }
    const fs::path path(value);
    return {default_id(path), path};
}

std::vector<ui::VisualArtifact> load_inputs(const Input& input) {
    if (fs::is_directory(input.path)) {
        std::vector<fs::path> files;
        for (const auto& entry : fs::directory_iterator(input.path)) {
            if (entry.is_regular_file() && entry.path().extension() == ".ppm")
                files.push_back(entry.path());
        }
        std::ranges::sort(files);
        if (files.empty())
            throw std::runtime_error("no PPM files in " + input.path.string());
        std::vector<ui::VisualArtifact> artifacts;
        artifacts.reserve(files.size());
        for (const auto& file : files) {
            auto artifact = ui::decode_ppm(input.id + "/" + default_id(file), file.string(),
                                           read_bytes(file));
            artifacts.push_back(std::move(artifact));
        }
        return artifacts;
    }
    if (!fs::is_regular_file(input.path))
        throw std::runtime_error("evidence input does not exist: " + input.path.string());
    return {ui::decode_ppm(input.id, input.path.string(), read_bytes(input.path))};
}

double parse_threshold(std::string_view value) {
    double threshold = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), threshold);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
        threshold < 0 || threshold > 100)
        throw std::invalid_argument("invalid --threshold (expected 0 to 100)");
    return threshold;
}

} // namespace

int run_evidence(const Arguments& args) {
    std::vector<Input> references, candidates;
    std::vector<std::string> positional;
    bool json = false;
    double threshold = 2.0;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const auto value = [&](std::string_view flag) -> std::string_view {
            if (arg.size() > flag.size() && arg.starts_with(flag))
                return arg.substr(flag.size() + (arg[flag.size()] == '=' ? 1 : 0));
            if (arg == flag && i + 1 < args.size()) return args[++i];
            throw std::invalid_argument("missing value for " + std::string(flag));
        };
        if (arg == "--help" || arg == "-h") {
            std::cout << usage;
            return 0;
        }
        if (arg == "--json") json = true;
        else if (arg == "--format" || arg.starts_with("--format=")) {
            const auto format = value("--format");
            if (format != "json" && format != "text")
                throw std::invalid_argument("unknown evidence format '" + std::string(format) + "'");
            json = format == "json";
        } else if (arg == "--threshold" || arg.starts_with("--threshold=")) {
            threshold = parse_threshold(value("--threshold"));
        } else if (arg == "--reference" || arg.starts_with("--reference=")) {
            references.push_back(parse_input(value("--reference"), "--reference"));
        } else if (arg == "--candidate" || arg.starts_with("--candidate=")) {
            candidates.push_back(parse_input(value("--candidate"), "--candidate"));
        } else if (!arg.empty() && !arg.starts_with('-')) {
            positional.emplace_back(arg);
        } else {
            throw std::invalid_argument("unexpected evidence argument '" + std::string(arg) + "'");
        }
    }
    if (!positional.empty()) {
        if (!references.empty() || !candidates.empty() || positional.size() != 2)
            throw std::invalid_argument("positional evidence input requires exactly two PPM paths");
        references.push_back(parse_input(positional[0], "reference"));
        candidates.push_back(parse_input(positional[1], "candidate"));
    }
    if (references.empty() || candidates.empty())
        throw std::invalid_argument("evidence requires --reference and --candidate");

    std::vector<ui::VisualArtifact> loaded_references, loaded_candidates;
    for (const auto& reference : references) {
        auto artifacts = load_inputs(reference);
        std::ranges::move(artifacts, std::back_inserter(loaded_references));
    }
    for (const auto& candidate : candidates) {
        auto artifacts = load_inputs(candidate);
        std::ranges::move(artifacts, std::back_inserter(loaded_candidates));
    }
    const auto matrix = ui::compute_deltae00_matrix(
        std::move(loaded_references), std::move(loaded_candidates), threshold);
    if (json) std::cout << ui::serialize_deltae00_matrix_json(matrix) << '\n';
    else std::cout << ui::render_deltae00_matrix_text(matrix);
    return matrix.pass ? 0 : 1;
}

} // namespace kova::ui_tool
