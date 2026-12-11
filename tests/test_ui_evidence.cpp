#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#endif

namespace {

namespace fs = std::filesystem;

struct Srgb8 {
    uint8_t r = 0, g = 0, b = 0;
};

void check(bool condition, std::string_view message = "check failed",
           const std::source_location location = std::source_location::current()) {
    if (condition) return;
    std::cerr << location.file_name() << ':' << location.line() << ": " << message << '\n';
    std::exit(EXIT_FAILURE);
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

std::vector<std::byte> ppm(uint32_t width, uint32_t height, std::initializer_list<Srgb8> colors) {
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
    // cmd.exe /c strips the first and last quote of a line that starts with one;
    // wrap the whole command so the quoted program path survives.
    command = "\"" + command + "\"";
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
    check(argc == 2, "usage: kova_ui_evidence_tests <kova-ui>");
    test_cli(argv[1]);
    return 0;
}
