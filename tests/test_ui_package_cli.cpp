#include "kova_client.hpp"
#include "kova/common/json.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <source_location>

namespace {

namespace fs = std::filesystem;
using kova::common::JsonReader;
using namespace kova::ui_tool;

void check(bool condition, std::string_view message,
           std::source_location at = std::source_location::current()) {
    if (!condition) throw std::runtime_error("line " + std::to_string(at.line()) + ": " + std::string(message));
}

void status(const ProcessOutput& result, int expected,
            std::source_location at = std::source_location::current()) {
    check(result.status == expected, "exit " + std::to_string(result.status) + "\n" + result.out + result.err, at);
}

void environment(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) unsetenv(name);
    else setenv(name, value.c_str(), 1);
#endif
}

std::string after(const Arguments& args, std::string_view flag) {
    const auto it = std::ranges::find(args, flag);
    check(it != args.end() && it + 1 != args.end(), flag);
    return it[1];
}

std::string property(const Arguments& args, std::string_view key) {
    const auto it = std::ranges::find_if(args, [&](const auto& arg) { return arg.starts_with(key); });
    check(it != args.end(), key);
    return it->substr(key.size());
}

void make_file(const fs::path& path, std::string_view content) {
    fs::create_directories(path.parent_path());
    write_file(path, content);
}

constexpr std::string_view test_arch() {
#if defined(__aarch64__) || defined(_M_ARM64)
    return "aarch64";
#elif defined(__i386__) || defined(_M_IX86)
    return "i686";
#else
    return "x86_64";
#endif
}

bool is_package_compiler_target(std::string_view target) {
    return target == "wasm32-unknown-unknown" ||
           target == std::string(test_arch()) + "-apple-darwin" ||
           target == std::string(test_arch()) + "-unknown-linux-gnu" ||
           target == std::string(test_arch()) + "-pc-windows-msvc";
}

int packager(const std::string& name, const Arguments& args) {
    std::ofstream log(std::getenv("KOVA_UI_PACKAGE_TEST_LOG"), std::ios::app);
    log << name << '\n';
    log.close();
    if (const auto fail = std::getenv("KOVA_UI_PACKAGE_TEST_FAIL"); fail && fail == name) return 17;
    if (name == "kova") {
        if (args.front() == "build") {
            if (std::getenv("KOVA_UI_PACKAGE_TEST_SKIP_BUILD")) return 0;
            check(fs::exists(args.at(1)), "compiler input path preserved");
            const auto output = after(args, "-o");
            check(fs::is_regular_file(property(args, "--link-lib=")), "compiler runtime archive");
            make_file(output, "native executable");
        } else {
            check(args.front() == "check" && is_package_compiler_target(property(args, "--target=")),
                  "package compiler target");
            make_file(property(args, "--emit-analysis="), R"json({
                "schema":"kova.analysis.v1","pointer_bytes":8,
                "sources":[{"id":1,"package":"x.ui","from_bundled":true}],
                "functions":[{
                    "name":"page","package":"fixture","link_name":"page",
                    "annotations":[{"qualified_name":"x.ui.view"}],
                    "kir_body":[["FN","page","struct:UiNode"],["RET",["call","Input",["struct","InputProps",
                      "value=",["call","$impl.Rx.const$str",["str","\"Package fixture\""]]]]]]
                }],
                "symbols":[{"name":"Input","link_name":"Input","package":"x.ui","span":{"source_id":1}}]
            })json");
        }
    } else if (name == "gradle") {
        check(fs::is_regular_file(fs::path(after(args, "-p")) / "settings.gradle.kts"), "Gradle project");
        check(std::ranges::find(args, ":assembleRelease") != args.end(), "Gradle assemble");
        const auto assets = fs::path(property(args, "-PkovaAssets=")) / "kova";
        size_t views = 0;
        for (const auto& entry : fs::directory_iterator(assets)) {
            check(entry.path().extension() == ".kview", "AAR portable app assets");
            check(read_file(entry.path()).starts_with("KVW1"), "AAR KView magic");
            ++views;
        }
        check(views == 1, "AAR view count");
        make_file(fs::path(property(args, "-PkovaBuildDir=")) / "outputs/aar/kova-android-release.aar", "AAR");
    } else if (name == "xcrun") {
        if (args.front() == "lipo") {
            check(args.size() == 6 && fs::exists(args[2]) && fs::exists(args[3]), "lipo two valid slices");
            make_file(after(args, "-output"), "universal archive");
        } else if (args.at(2) == "clang") {
            const auto source = read_file(after(args, "-c"));
            check(source.find("0x4b,0x56,0x57,0x31") != source.npos, "Apple KView bytes");
            check(source.find("kova_demo_package_resources") != source.npos, "Apple resource accessor");
            make_file(after(args, "-o"), "object file");
        } else {
            check(args.at(2) == "libtool" && fs::is_regular_file(args.back()), "libtool object");
            make_file(after(args, "-o"), "static library");
        }
    } else if (name == "xcodebuild") {
        check(args.front() == "-create-xcframework", "create XCFramework");
        for (size_t i = 1; i + 1 < args.size(); ++i) {
            if (args[i] == "-library") check(fs::is_regular_file(args[i + 1]), "XCFramework library");
            if (args[i] == "-headers")
                check(fs::is_regular_file(fs::path(args[i + 1]) / "kova_demo_package_resources.h"),
                      "XCFramework header");
        }
        make_file(fs::path(after(args, "-output")) / "Info.plist", "XCFramework");
    } else if (name == "appimagetool") {
        const fs::path app = args.front();
        check(read_file(app / "org.kova.app_demo_package.desktop").find("Exec=demo-package") != std::string::npos,
              "AppImage desktop entry");
        check(fs::exists(app / "usr/bin/demo-package") && fs::exists(app / "AppRun"), "AppImage launcher");
        make_file(args.at(1), "AppImage");
    } else if (name == "flatpak") {
        if (args.front() == "build-init") {
            check(args.at(2) == "org.kova.app_demo_package", "Flatpak app ID");
            fs::create_directories(args.at(1));
        } else if (args.front() == "build-finish") {
            const fs::path app = args.back();
            check(fs::is_regular_file(app / "files/bin/demo-package") &&
                  fs::is_regular_file(app / "files/share/applications/org.kova.app_demo_package.desktop"),
                  "Flatpak executable and desktop entry");
        } else if (args.front() == "build-export") {
            fs::create_directories(args.at(1));
        } else {
            check(args.front() == "build-bundle" && fs::is_directory(args.at(1)), "Flatpak repo");
            make_file(args.at(2), "Flatpak");
        }
    } else {
        throw std::runtime_error("unexpected packager " + name);
    }
    std::cout << "packager output\n";
    return 0;
}

void fake_tools(const fs::path& self, const fs::path& tools) {
    fs::create_directory(tools);
    for (const auto* name : {"kova", "xcrun", "xcodebuild", "appimagetool", "flatpak"}) {
        const auto tool = tools / (std::string(name) + self.extension().string());
        fs::copy_file(self, tool);
    }
    const auto* previous_path = std::getenv("PATH");
#ifdef _WIN32
    constexpr char separator = ';';
#else
    constexpr char separator = ':';
#endif
    environment("PATH", tools.string() + separator + (previous_path ? previous_path : ""));
    environment("KOVA_BIN", (tools / ("kova" + self.extension().string())).string());
#ifdef _WIN32
    const auto launcher = tools / "launchers" / ("gradle" + self.extension().string());
    fs::create_directories(launcher.parent_path());
    fs::copy_file(self, launcher);
    write_file(tools / "gradle.bat", "@\"%~dp0launchers\\gradle.exe\" %*\r\n");
    environment("KOVA_GRADLE", "");
#else
    const auto gradle = tools / ("gradle" + self.extension().string());
    fs::copy_file(self, gradle);
    environment("KOVA_GRADLE", (tools / ("gradle" + self.extension().string())).string());
#endif
}

#ifdef _WIN32
void batch_arguments_reject_cmd_expansion(const fs::path& tools) {
    for (const auto& argument : {"%PATH%", "literal!", "embedded\"quote", "line\nbreak"}) {
        const auto rejected = run_process(tools / "gradle.bat", {argument});
        check(rejected.status == 126 && rejected.out.empty() &&
              rejected.err.find("cannot run") != std::string::npos,
              std::string("unsafe batch argument was launched: ") + argument);
    }
}

void batch_launcher_ignores_working_directory(const fs::path& root, const fs::path& self) {
    const auto shadow = root / "cmd-shadow";
    fs::create_directory(shadow);
    fs::copy_file(self, shadow / "cmd.exe");
    write_file(shadow / "safe.bat", "@exit /b 0\r\n");
    status(run_process(shadow / "safe.bat", {}, shadow), 0);
}
#endif

void package_cli(const fs::path& self, const fs::path& built_tool) {
    const ScratchDirectory fixture;
    const auto root = fixture.path();
    const auto tools = root / "tool chain";
    const auto log = root / "packager-log";
    fake_tools(self, tools);
#ifdef _WIN32
    batch_arguments_reject_cmd_expansion(tools);
    batch_launcher_ignores_working_directory(root, self);
#endif
    environment("KOVA_UI_PACKAGE_TEST_LOG", log.string());
    const auto tool = tools / built_tool.filename();
    fs::copy_file(built_tool, tool);
    for (const auto* platform : {"apple-darwin", "unknown-linux-gnu", "pc-windows-msvc"}) {
        make_file(tools / "lib" / (std::string(test_arch()) + '-' + platform) / "libkova_kview_rt.a", "archive");
    }

    // Spaces and shell metacharacters exercise argv passing without shell parsing.
    const auto source = root / "input=@work" / "demo package.kova";
    const auto output = root / "dist & more";
    make_file(source, "// mocked app\n");

    const auto package_to = [&](std::string_view target, const fs::path& destination,
                                Arguments extra = {}) {
        Arguments args{"package", "--target", std::string(target), "--input", source.string(),
                       "--out", destination.string()};
        args.insert(args.end(), extra.begin(), extra.end());
        return run_process(tool, args);
    };
    const auto package = [&](std::string_view target, Arguments extra = {}) {
        return package_to(target, output, std::move(extra));
    };

    const auto help = run_process(tool, {"package", "--help"});
    status(help, 0);
    check(help.out.find("--dry-run") != std::string::npos, "package help");
    check(run_process(tool, {"--help"}).out.find("package") != std::string::npos, "top-level help");

    const auto dry = package("all", {"--dry-run", "--json"});
    status(dry, 0);
    check(dry.err.empty() && dry.out == package("all", {"--json", "--dry-run", "--format=auto"}).out,
          "deterministic dry run");
    check(!fs::exists(output) && !fs::exists(log), "dry run has no tool or output side effects");
    const auto parsed = JsonReader(dry.out).read();
    check(parsed.at("schema").text() == "kova.ui.package.v1", "manifest version");
    const auto& artifacts = parsed.at("artifacts").items();
    constexpr std::array targets{"android", "ios", "macos", "linux", "windows", "web"};
    constexpr std::array formats{"aar", "xcframework", "app", "appimage", "exe", "web"};
    check(artifacts.size() == targets.size(), "all target count");
    for (size_t i = 0; i < targets.size(); ++i) {
        check(artifacts[i].at("target").text() == targets[i] && artifacts[i].at("format").text() == formats[i],
              "all defaults and target order");
        check(artifacts[i].at("steps").items().size() >= 2, "complete plan");
    }
    const auto flatpak = package("linux", {"--format", "flatpak", "--dry-run"});
    status(flatpak, 0);
    check(flatpak.out.find("build-bundle") != std::string::npos, "flatpak plan");
    const auto mac_library = package("macos", {"--format=xcframework", "--dry-run"});
    status(mac_library, 0);
    check(mac_library.out.find("macosx") != std::string::npos && mac_library.out.find("lipo") != std::string::npos &&
          mac_library.out.find("iphoneos") == std::string::npos, "macOS xcframework plan");
    const auto project = root / "kova project";
    fs::create_directory(project);
    status(run_process(tool, {"package", "--target=web", "--input=" + project.string(),
                              "--out=" + output.string(), "--dry-run"}), 0);

    for (const auto& [target, extra] : std::vector<std::pair<std::string, Arguments>>{
            {"plan9", {"--dry-run"}}, {"all", {"--format=aar"}}, {"ios", {"--format=app"}},
            {"web", {"--format=zip"}}, {"web", {"--format"}}, {"web", {"--format="}},
            {"web", {"--json=true"}}, {"web", {"--target=ios"}}, {"web", {"--unknown"}}}) {
        status(package(target, extra), 2);
    }
    status(run_process(tool, {"package", "--target=web", "--input=missing.kova",
                              "--out=" + output.string(), "--dry-run"}), 2);
    status(run_process(tool, {"package", "--target=web", "--input=" + source.string(),
                              "--out=" + source.string(), "--dry-run"}), 2);
    const auto overlap = root / "overlap";
    const auto exact_input = overlap / "web" / "kova-project";
    const auto ancestor_input = overlap / "web" / "nested" / "nested";
    make_file(exact_input / "keep.txt", "exact");
    make_file(ancestor_input / "keep.txt", "ancestor");
    for (const auto& input : {exact_input, ancestor_input}) {
        status(run_process(tool, {"package", "--target=web", "--input=" + input.string(),
                                  "--out=" + overlap.string()}), 2);
        check(read_file(input / "keep.txt") == (input == exact_input ? "exact" : "ancestor"),
              "overlapping package input is preserved");
    }
    const auto linked_output = root / "linked output";
    const auto outside = root / "outside target";
    fs::create_directory(linked_output);
    make_file(outside / "demo-package" / "keep.txt", "outside");
    fs::create_directory_symlink(outside, linked_output / "web");
    status(package_to("web", linked_output), 1);
    check(read_file(outside / "demo-package" / "keep.txt") == "outside",
          "linked package target is not replaced");

    const auto built = package("all", {"--json"});
    status(built, 0);
    check(built.out == dry.out && built.err.find("packager output") != std::string::npos,
          "execution emits the plan and keeps compiler logs out of JSON");
    const auto manifest_file = output / "package-manifest.json";
    check(read_file(manifest_file) == dry.out, "persisted manifest matches plan");
    check(read_file(output / "android/demo-package.aar") == "AAR", "Android artifact");
    check(read_file(output / "ios/demo-package.xcframework/Info.plist") == "XCFramework", "iOS artifact");
    check(read_file(output / "macos/demo-package.app/Contents/MacOS/demo-package") == "native executable",
          "macOS app binary");
    check(read_file(output / "macos/demo-package.app/Contents/Info.plist").find("CFBundleExecutable") !=
          std::string::npos, "macOS plist");
    check(read_file(output / "linux/demo-package.AppImage") == "AppImage", "AppImage artifact");
    check(read_file(output / "windows/demo-package.exe") == "native executable", "Windows artifact");
    const auto web = output / "web/demo-package";
    check(read_file(web / "index.html").find("Package fixture") != std::string::npos &&
          fs::is_regular_file(web / "kova-ui-resume.mjs"), "static SSR web artifact");
    check(read_file(log).find("appimagetool") != std::string::npos, "platform packagers executed");

    // A failed tool preserves the already published release even if prior
    // targets in the same plan finished successfully.
    write_file(output / "android/demo-package.aar", "prior Android release");
    environment("KOVA_UI_PACKAGE_TEST_FAIL", "appimagetool");
    const auto failed = package("all", {"--json"});
    status(failed, 17);
    check(failed.out.empty() && failed.err.find("appimagetool") != std::string::npos, "tool failure surfaced");
    check(read_file(output / "android/demo-package.aar") == "prior Android release" &&
          read_file(manifest_file) == dry.out, "failed build preserved outputs");
    environment("KOVA_UI_PACKAGE_TEST_FAIL", "");

    environment("KOVA_UI_PACKAGE_TEST_SKIP_BUILD", "1");
    const auto incomplete = package("macos", {"--json"});
    status(incomplete, 1);
    check(incomplete.out.empty() && incomplete.err.find("incomplete app bundle") != std::string::npos &&
          read_file(manifest_file) == dry.out, "incomplete bundle preserved manifest");
    environment("KOVA_UI_PACKAGE_TEST_SKIP_BUILD", "");

    status(package("linux", {"--format=flatpak"}), 0);
    check(read_file(output / "linux/demo-package.flatpak") == "Flatpak", "Flatpak artifact");
    status(package("macos", {"--format=xcframework"}), 0);
    check(fs::exists(output / "macos/demo-package.xcframework/Info.plist"), "macOS xcframework artifact");

    write_file(web / "stale.html", "stale artifact");
    status(package("web"), 0);
    check(!fs::exists(web / "stale.html"), "repeat build replaces complete web bundle");
    for (const auto& entry : fs::directory_iterator(output))
        check(!entry.path().filename().string().starts_with("kova-ui-"), "scratch cleanup");
}

} // namespace

int main(int argc, char** argv) try {
    if (std::getenv("KOVA_UI_PACKAGE_TEST_LOG"))
        return packager(fs::path(argv[0]).stem().string(), Arguments(argv + 1, argv + argc));
    check(argc == 2, "expected kova-ui path");
    package_cli(fs::canonical(argv[0]), fs::canonical(argv[1]));
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
