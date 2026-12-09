#include "ui_build.hpp"
#include "ui_dev.hpp"
#include "ui_evidence.hpp"
#include "ui_fmt.hpp"
#include "ui_lint.hpp"
#include "ui_run.hpp"
#include "ui_package.hpp"
#include "ui_sim.hpp"
#include "ui_verify.hpp"
#include "ui_vocab.hpp"

#include <iostream>
#include <filesystem>

int main(int argc, char** argv) {
    using namespace kova::ui_tool;
    constexpr auto usage =
        "usage: kova-ui <command> [args...]\n"
        "\n"
        "  check   Check UI sources and emit ViewHIR or state schemas\n"
        "  dev     Start the UI preview and watch for changes\n"
        "  evidence Compare rendered outputs with a CIEDE2000 matrix\n"
        "  fmt     Format Kova sources and order Props fields\n"
        "  lint    Report compiler and UI lint warnings\n"
        "  run     Run a ViewHIR unit with --target=tui\n"
        "  sim     Trace a ViewHIR unit or gate workbench frame times\n"
        "  verify  Verify RFC-0010/0011 Settings conformance and host evidence\n"
        "  build   Build a native UI executable or web assets\n"
        "  package Package a Kova UI application for distribution\n"
        "  vocab   Print the deterministic UI component and agent vocabulary\n";
    const std::string_view command = argc > 1 ? argv[1] : "";
    if (command == "--help" || command == "-h") {
        std::cout << usage;
        return 0;
    }
    try {
        const auto directory = executable_directory(argv[0]);
        const KovaClient client(directory);
        Arguments args;
        for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);
        if (command == "check") return run_check(client, args);
        if (command == "dev") return run_dev(client, args);
        if (command == "evidence") return run_evidence(args);
        if (command == "fmt") return run_fmt(client, args);
        if (command == "lint") return run_lint(client, args);
        if (command == "run" || (command == "sim" && selects_tui(args))) return run_tui(args);
        if (command == "sim") return run_sim(args);
        if (command == "verify")
            return run_verify(args, executable_directory(argv[0]) /
                                      std::filesystem::path(argv[0]).filename());
        if (command == "build") return run_build(client, args, directory);
        if (command == "package")
            return run_package(args, directory / std::filesystem::path(argv[0]).filename());
        if (command == "vocab") return run_vocab(args);
        if (!command.empty()) std::cerr << "kova-ui: unknown command '" << command << "'\n";
        std::cerr << usage;
        return 2;
    } catch (const std::invalid_argument& error) {
        std::cerr << "kova-ui: " << error.what() << '\n';
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "kova-ui: " << error.what() << '\n';
        return 1;
    }
}
