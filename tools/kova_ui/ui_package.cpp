#include "ui_package.hpp"

#include "kova/obs/agent_stream.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <ranges>
#include <set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace kova::ui_tool {
namespace fs = std::filesystem;
namespace {

using obs::JsonValue;
constexpr std::string_view usage =
    "usage: kova ui package --target <android|ios|macos|linux|windows|web|all>\n"
    "                        --input <app.kova|dir> --out <dir>\n"
    "                        [--format <aar|xcframework|app|appimage|flatpak|exe|web|auto>]\n"
    "                        [--dry-run] [--json]\n"
    "\n"
    "Writes <out>/<target>/<app>.<format> and <out>/package-manifest.json.\n"
    "Web bundles are directories named <out>/web/<app>.\n"
    "Defaults are aar, xcframework, app, appimage, exe and web in target order.\n"
    "'all' uses each target's default format. Dry-run prints the plan without running tools.\n"
    "Android and Apple libraries embed KView modules for use by a native host.\n"
    "Execution requires the platform packagers and Kova toolchain shown in the plan.\n";

struct Options {
    std::string target;
    fs::path input;
    fs::path out;
    std::string format = "auto";
    bool dry_run = false;
    bool json = false;
};

Options parse(const Arguments& args) {
    Options options;
    std::set<std::string> seen;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        const auto equal = arg.find('=');
        const auto name = arg.substr(0, equal);
        if (!seen.emplace(name).second) throw std::invalid_argument("duplicate package option " + std::string(name));
        if ((name == "--dry-run" || name == "--json") && equal == arg.npos) {
            (name == "--dry-run" ? options.dry_run : options.json) = true;
            continue;
        }
        if (name != "--target" && name != "--input" && name != "--out" && name != "--format")
            throw std::invalid_argument("unknown package option " + std::string(arg));
        const std::string_view value = equal != arg.npos ? arg.substr(equal + 1)
            : i + 1 < args.size() && !args[i + 1].starts_with("--") ? args[++i] : std::string_view{};
        if (value.empty()) throw std::invalid_argument("missing value for " + std::string(name));
        if (name == "--target") options.target = value;
        if (name == "--input") options.input = value;
        if (name == "--out") options.out = value;
        if (name == "--format") options.format = value;
    }
    if (options.target.empty() || options.input.empty() || options.out.empty())
        throw std::invalid_argument("package requires --target, --input and --out");
    if (!fs::is_directory(options.input) &&
        !(options.input.extension() == ".kova" && fs::is_regular_file(options.input)))
        throw std::invalid_argument("package input must be an existing .kova file or directory");
    options.input = fs::canonical(options.input);
    options.out = fs::weakly_canonical(fs::absolute(options.out));
    if (fs::exists(options.out) && !fs::is_directory(options.out))
        throw std::invalid_argument("package output must be a directory");
    return options;
}

struct Target {
    std::string_view name;
    std::string_view format;
    std::string_view alternate;
};

constexpr Target targets[] = {
    {"android", "aar", {}}, {"ios", "xcframework", {}}, {"macos", "app", "xcframework"},
    {"linux", "appimage", "flatpak"}, {"windows", "exe", {}}, {"web", "web", {}},
};

enum class Operation { Run, Write, Copy, Directory, Executable, Views, AppleResources };

struct StepArgument {
    std::string value;
    bool staged = false;
};

StepArgument literal(std::string value) { return {std::move(value), false}; }
StepArgument stage(std::string value) { return {std::move(value), true}; }

struct Step {
    Operation operation;
    StepArgument subject;
    std::vector<StepArgument> args;
};

struct Build {
    std::string target;
    std::string format;
    fs::path artifact;
    std::string staged;
    bool directory_artifact;
    std::vector<Step> steps;

    void run(std::string tool, std::vector<StepArgument> args) {
        steps.push_back({Operation::Run, literal(std::move(tool)), std::move(args)});
    }
    void write(std::string path, std::string content) {
        steps.push_back({Operation::Write, stage(std::move(path)), {literal(std::move(content))}});
    }
    void copy(std::string from, std::string to) {
        steps.push_back({Operation::Copy, stage(std::move(from)), {stage(std::move(to))}});
    }
    void directory(std::string path) {
        steps.push_back({Operation::Directory, stage(std::move(path)), {}});
    }
    void executable(std::string path) {
        steps.push_back({Operation::Executable, stage(std::move(path)), {}});
    }
    void views(std::string from, std::string to) {
        steps.push_back({Operation::Views, stage(std::move(from)), {stage(std::move(to))}});
    }
    void apple_resources(std::string from, std::string work, std::string app) {
        steps.push_back({Operation::AppleResources, stage(std::move(from)),
                         {stage(std::move(work)), literal(std::move(app))}});
    }
};

std::string app_name(const fs::path& input) {
    std::string name = (fs::is_directory(input) ? input.filename() : input.stem()).string();
    for (char& c : name) {
        if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
            !(c >= '0' && c <= '9') && c != '_' && c != '-') c = '-';
    }
    return name.empty() ? "app" : name;
}

std::string identifier(std::string name) {
    for (char& c : name) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '-') c = '_';
    }
    return name;
}

std::string android_project(const fs::path& tool_directory) {
    const auto installed = tool_directory.parent_path() / "share/kova-ui/packaging/android";
    if (fs::is_regular_file(installed / "settings.gradle.kts")) return installed.string();
    return (fs::path(KOVA_UI_SOURCE_ROOT) / "packaging/android").string();
}

std::string gradle_tool() {
    if (const auto* override = std::getenv("KOVA_GRADLE"); override && *override) return override;
    return "gradle";
}

void ui_build(Build& build, const Options& options, std::string_view target, const std::string& out) {
    build.run("kova-ui", {literal("build"), literal(options.input.string()),
                          literal("--target=" + std::string(target)), literal("-o"), stage(out)});
}

void apple_library(Build& build, const Options& options, const std::string& work, const std::string& name) {
    const auto portable = work + "/portable";
    const auto library = "/libkova_" + identifier(name) + ".a";
    ui_build(build, options, "web", portable);
    build.apple_resources(portable, work, identifier(name));
    std::vector<StepArgument> framework{literal("-create-xcframework")};
    const auto add_variant = [&](std::string_view sdk, std::string_view min_version,
                                 std::initializer_list<std::string_view> architectures) {
        std::vector<StepArgument> slices;
        for (const auto arch : architectures) {
            const auto slice = work + '/' + std::string(sdk) + '-' + std::string(arch);
            const auto object = slice + "/app.o";
            build.directory(slice);
            build.run("xcrun", {literal("--sdk"), literal(std::string(sdk)), literal("clang"),
                literal("-arch"), literal(std::string(arch)), literal(std::string(min_version)),
                literal("-O2"), literal("-c"), stage(work + "/app.c"), literal("-o"), stage(object)});
            build.run("xcrun", {literal("--sdk"), literal(std::string(sdk)), literal("libtool"),
                literal("-static"), literal("-o"), stage(slice + library), stage(object)});
            slices.push_back(stage(slice + library));
        }
        auto combined = slices.front();
        if (slices.size() > 1) {
            const auto variant = work + '/' + std::string(sdk);
            build.directory(variant);
            combined = stage(variant + library);
            std::vector<StepArgument> lipo{literal("lipo"), literal("-create")};
            lipo.insert(lipo.end(), slices.begin(), slices.end());
            lipo.insert(lipo.end(), {literal("-output"), combined});
            build.run("xcrun", std::move(lipo));
        }
        framework.insert(framework.end(), {literal("-library"), combined,
                                          literal("-headers"), stage(work + "/headers")});
    };

    if (build.target == "ios") {
        add_variant("iphoneos", "-miphoneos-version-min=15.0", {"arm64"});
        add_variant("iphonesimulator", "-mios-simulator-version-min=15.0", {"arm64", "x86_64"});
    } else {
        add_variant("macosx", "-mmacosx-version-min=12.0", {"arm64", "x86_64"});
    }
    framework.insert(framework.end(), {literal("-output"), stage(build.staged)});
    build.run("xcodebuild", std::move(framework));
}

std::string desktop_file(const std::string& name, const std::string& icon) {
    return "[Desktop Entry]\nType=Application\nName=" + name + "\nExec=" + name +
           "\nIcon=" + icon + "\nCategories=Utility;\nTerminal=false\n";
}

Build make_build(const Target& target, const Options& options, const fs::path& tool_directory) {
    const std::string format(options.format == "auto" ? target.format : options.format);
    if (format != target.format && format != target.alternate)
        throw std::invalid_argument("format '" + format + "' is incompatible with target '" + std::string(target.name) + "'");
    const auto name = app_name(options.input);
    const auto id = "org.kova.app_" + identifier(name);
    const auto extension = format == "web" ? "" : format == "appimage" ? ".AppImage" : "." + format;
    const auto artifact_name = name + extension;
    const auto work = "@work/" + std::string(target.name);
    Build build{std::string(target.name), format, options.out / target.name / artifact_name,
                work + '/' + artifact_name, format == "web" || format == "app" || format == "xcframework", {}};
    build.directory(work);
    if (format == "web") {
        ui_build(build, options, "web", build.staged);
    } else if (format == "aar") {
        ui_build(build, options, "web", work + "/portable");
        build.views(work + "/portable", work + "/assets/kova");
        build.run(gradle_tool(), {literal("-p"), literal(android_project(tool_directory)),
            literal(":assembleRelease"), literal("--console=plain"),
            literal("--project-cache-dir"), stage(work + "/gradle-cache"),
            stage("-PkovaAssets=" + work + "/assets"),
            stage("-PkovaBuildDir=" + work + "/gradle"),
            stage("-PkovaNativeDir=" + work + "/native")});
        build.copy(work + "/gradle/outputs/aar/kova-android-release.aar", build.staged);
    } else if (format == "xcframework") {
        apple_library(build, options, work, name);
    } else if (format == "app") {
        const auto contents = build.staged + "/Contents";
        build.directory(contents + "/MacOS");
        ui_build(build, options, "macos", contents + "/MacOS/" + name);
        std::string bundle_name = identifier(name);
        std::ranges::replace(bundle_name, '_', '-');
        build.write(contents + "/Info.plist",
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>CFBundleIdentifier</key><string>org.kova.app-" + bundle_name + "</string>\n"
            "<key>CFBundleExecutable</key><string>" + name + "</string>\n"
            "<key>CFBundleName</key><string>" + name + "</string>\n"
            "<key>CFBundlePackageType</key><string>APPL</string>\n"
            "<key>CFBundleVersion</key><string>1</string>\n"
            "<key>CFBundleShortVersionString</key><string>1.0</string>\n"
            "</dict></plist>\n");
    } else if (format == "appimage") {
        const auto app = work + "/AppDir";
        build.directory(app + "/usr/bin");
        ui_build(build, options, "linux", app + "/usr/bin/" + name);
        build.write(app + "/" + id + ".desktop", desktop_file(name, id));
        build.write(app + "/" + id + ".svg",
            "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"64\" height=\"64\" viewBox=\"0 0 64 64\">"
            "<rect x=\"6\" y=\"10\" width=\"52\" height=\"44\" rx=\"6\" fill=\"#183650\"/>"
            "<path d=\"M16 23h32M16 32h18M16 41h26\" stroke=\"white\" stroke-width=\"3\"/></svg>\n");
        build.write(app + "/AppRun", "#!/bin/sh\n"
            "appdir=\"$(dirname -- \"$0\")\"\nexec \"$appdir/usr/bin/" + name + "\" \"$@\"\n");
        build.executable(app + "/AppRun");
        build.run("appimagetool", {stage(app), stage(build.staged)});
    } else if (format == "flatpak") {
        const auto app = work + "/flatpak";
        const auto repo = work + "/repo";
        build.run("flatpak", {literal("build-init"), stage(app), literal(id),
            literal("org.freedesktop.Sdk"), literal("org.freedesktop.Platform"), literal("25.08")});
        build.directory(app + "/files/bin");
        ui_build(build, options, "linux", app + "/files/bin/" + name);
        build.write(app + "/files/share/applications/" + id + ".desktop", desktop_file(name, "application-x-executable"));
        build.run("flatpak", {literal("build-finish"), literal("--command=" + name),
            literal("--share=ipc"), literal("--socket=x11"), literal("--socket=wayland"), stage(app)});
        build.run("flatpak", {literal("build-export"), stage(repo), stage(app)});
        build.run("flatpak", {literal("build-bundle"), stage(repo), stage(build.staged), literal(id)});
    } else {
        ui_build(build, options, "windows", build.staged);
    }
    return build;
}

std::vector<Build> plan(const Options& options, const fs::path& tool_directory) {
    const auto validate_artifacts = [&](std::vector<Build> builds) {
        for (const auto& build : builds) {
            std::error_code error;
            const auto relative = fs::relative(options.input, build.artifact, error);
            if (!error && std::ranges::none_of(relative, [](const auto& part) { return part == ".."; }))
                throw std::invalid_argument("package artifact " + build.artifact.string() +
                                            " would replace input " + options.input.string());
        }
        return builds;
    };
    if (options.target == "all") {
        if (options.format != "auto") throw std::invalid_argument("target 'all' requires format 'auto'");
        std::vector<Build> builds;
        for (const auto& target : targets) builds.push_back(make_build(target, options, tool_directory));
        return validate_artifacts(std::move(builds));
    }
    for (const auto& target : targets) {
        if (options.target == target.name)
            return validate_artifacts({make_build(target, options, tool_directory)});
    }
    throw std::invalid_argument("unknown package target '" + options.target + "'");
}

const char* operation_name(Operation operation) {
    switch (operation) {
    case Operation::Run: return "run";
    case Operation::Write: return "write";
    case Operation::Copy: return "copy";
    case Operation::Directory: return "mkdir";
    case Operation::Executable: return "chmod-executable";
    case Operation::Views: return "collect-views";
    case Operation::AppleResources: return "embed-apple-resources";
    }
    throw std::logic_error("invalid package operation");
}

std::string manifest(const Options& options, const std::vector<Build>& builds) {
    JsonValue::Array entries;
    for (const auto& build : builds) {
        JsonValue::Array steps;
        for (const auto& step : build.steps) {
            JsonValue::Array args;
            for (const auto& arg : step.args) args.push_back(JsonValue::string(arg.value));
            steps.push_back(JsonValue::object({
                {"operation", JsonValue::string(operation_name(step.operation))},
                {"subject", JsonValue::string(step.subject.value)},
                {"args", JsonValue::array(std::move(args))},
            }));
        }
        entries.push_back(JsonValue::object({
            {"target", JsonValue::string(build.target)}, {"format", JsonValue::string(build.format)},
            {"artifact", JsonValue::string(build.artifact.generic_string())},
            {"steps", JsonValue::array(std::move(steps))},
        }));
    }
    return JsonValue::object({
        {"schema", JsonValue::string("kova.ui.package.v1")},
        {"input", JsonValue::string(options.input.generic_string())},
        {"out", JsonValue::string(options.out.generic_string())},
        {"artifacts", JsonValue::array(std::move(entries))},
    }).serialize() + '\n';
}

std::string resolve(const StepArgument& argument, const fs::path& work) {
    if (!argument.staged) return argument.value;
    const auto text = std::string_view(argument.value);
    if (text.starts_with("@work/")) return work.string() + std::string(text.substr(5));
    const auto equals = text.find('=');
    if (equals != text.npos && text.substr(equals + 1).starts_with("@work/"))
        return std::string(text.substr(0, equals + 1)) + work.string() + std::string(text.substr(equals + 6));
    throw std::logic_error("staged package argument lacks @work marker: " + argument.value);
}

std::vector<fs::path> view_resources(const fs::path& portable) {
    std::vector<fs::path> result;
    bool has_view = false;
    for (const auto& entry : fs::directory_iterator(portable)) {
        if (!entry.is_regular_file()) continue;
        const auto path = entry.path();
        const bool view = path.extension() == ".kview";
        if (view || path.filename().string().ends_with(".agent.v1.json")) result.push_back(path);
        has_view |= view;
    }
    if (!has_view) throw std::runtime_error("compiler emitted no KView modules in " + portable.string());
    std::ranges::sort(result);
    return result;
}

void embed_apple_resources(const fs::path& portable, const fs::path& work, const std::string& app) {
    const auto resources = view_resources(portable);
    const auto symbol = "kova_" + app + "_resources";
    const auto header = symbol + ".h";
    fs::create_directories(work / "headers");
    write_file(work / "headers" / header,
        "#pragma once\n#include <stddef.h>\n#include <stdint.h>\n"
        "#ifdef __cplusplus\nextern \"C\" {\n#endif\n"
        "#ifndef KOVA_PACKAGE_RESOURCE_DEFINED\n#define KOVA_PACKAGE_RESOURCE_DEFINED\n"
        "typedef struct { const char *name; const uint8_t *data; size_t size; } KovaPackageResource;\n#endif\n"
        "const KovaPackageResource *" + symbol + "(size_t *count);\n"
        "#ifdef __cplusplus\n}\n#endif\n");
    std::string source = "#include \"headers/" + header + "\"\n";
    std::string table;
    constexpr std::string_view hex = "0123456789abcdef";
    for (size_t i = 0; i < resources.size(); ++i) {
        const auto variable = "resource_" + std::to_string(i);
        source += "static const uint8_t " + variable + "[] = {\n";
        size_t count = 0;
        for (unsigned char byte : read_file(resources[i])) {
            source += "0x";
            source += hex[byte >> 4];
            source += hex[byte & 15];
            source += ',';
            if (++count % 16 == 0) source += '\n';
        }
        source += "\n};\n";
        // The existing web builder names its portable app resources by view ID.
        table += "    {" + obs::json_quote(resources[i].filename().string()) + ", " + variable +
                 ", sizeof(" + variable + ")},\n";
    }
    source += "static const KovaPackageResource resources[] = {\n" + table + "};\n"
        "const KovaPackageResource *" + symbol + "(size_t *count) {\n"
        "    if (count) *count = sizeof(resources) / sizeof(resources[0]);\n"
        "    return resources;\n}\n";
    write_file(work / "app.c", source);
}

int execute(const Step& step, const fs::path& work, const fs::path& executable) {
    const auto subject = resolve(step.subject, work);
    const auto path = [&](size_t index) { return fs::path(resolve(step.args.at(index), work)); };
    switch (step.operation) {
    case Operation::Run: {
        Arguments args;
        for (const auto& arg : step.args) args.push_back(resolve(arg, work));
        const auto result = run_process(subject == "kova-ui" ? executable : fs::path(subject), args);
        std::cerr << result.out << result.err;
        if (result.status != 0)
            std::cerr << "kova-ui: package step '" << step.subject.value << "' exited with status "
                      << result.status << '\n';
        return result.status;
    }
    case Operation::Directory:
        fs::create_directories(subject);
        break;
    case Operation::Copy:
        fs::copy_file(subject, path(0));
        break;
    case Operation::Write:
        fs::create_directories(fs::path(subject).parent_path());
        write_file(subject, step.args.front().value);
        break;
    case Operation::Executable:
        fs::permissions(subject, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                        fs::perm_options::add);
        break;
    case Operation::Views:
        fs::create_directories(path(0));
        for (const auto& resource : view_resources(subject))
            fs::copy_file(resource, path(0) / resource.filename());
        break;
    case Operation::AppleResources:
        embed_apple_resources(subject, path(0), step.args.at(1).value);
        break;
    }
    return 0;
}

struct Publication {
    fs::path staged;
    fs::path destination;
    bool directory = false;
    fs::path backup;
    bool published = false;
};

bool linked_path(const fs::path& path) {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    std::error_code error;
    return fs::symlink_status(path, error).type() == fs::file_type::symlink;
#endif
}

void require_unlinked_destination(const fs::path& root, const fs::path& destination) {
    const auto relative = destination.lexically_normal().lexically_relative(root);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
        throw std::runtime_error("package destination escapes output root: " + destination.string());
    for (auto parent = destination.parent_path(); parent != root; parent = parent.parent_path()) {
        if (parent.empty())
            throw std::runtime_error("package destination escapes output root: " + destination.string());
        if (linked_path(parent))
            throw std::runtime_error("package destination has a linked parent: " + parent.string());
    }
    if (linked_path(destination))
        throw std::runtime_error("package destination is a link: " + destination.string());
}

class PublicationLock {
public:
    explicit PublicationLock(const fs::path& output) : path_(output / ".kova-package-publishing") {
        if (!fs::create_directory(path_))
            throw std::runtime_error("another package publication is in progress in " + output.string());
    }

    ~PublicationLock() {
        std::error_code ignored;
        fs::remove(path_, ignored);
    }

private:
    fs::path path_;
};

void publish(std::vector<Publication>& entries, const fs::path& output, const fs::path& work) {
    const PublicationLock lock(work.parent_path());
    const auto root = fs::weakly_canonical(fs::absolute(output));
    for (auto& entry : entries) {
        if (entry.directory ? !fs::is_directory(entry.staged)
                            : !fs::is_regular_file(entry.staged) || fs::file_size(entry.staged) == 0)
            throw std::runtime_error("packager did not produce " + entry.destination.string());
        require_unlinked_destination(root, entry.destination);
        fs::create_directories(entry.destination.parent_path());
        require_unlinked_destination(root, entry.destination);
        std::error_code error;
        const auto status = fs::symlink_status(entry.destination, error);
        if (status.type() != fs::file_type::not_found &&
            !(entry.directory ? fs::is_directory(status) : fs::is_regular_file(status)))
            throw std::runtime_error("cannot replace " + entry.destination.string());
    }
    try {
        for (size_t i = 0; i < entries.size(); ++i) {
            auto& entry = entries[i];
            require_unlinked_destination(root, entry.destination);
            if (fs::exists(entry.destination)) {
                auto backup = work / ("previous-" + std::to_string(i));
                fs::rename(entry.destination, backup);
                entry.backup = std::move(backup);
            }
            require_unlinked_destination(root, entry.destination);
            fs::rename(entry.staged, entry.destination);
            entry.published = true;
        }
    } catch (...) {
        for (auto& entry : entries | std::views::reverse) {
            std::error_code ignored;
            if (entry.published) {
                try {
                    require_unlinked_destination(root, entry.destination);
                    fs::rename(entry.destination, entry.staged);
                } catch (...) {
                }
            }
            if (!entry.backup.empty()) fs::rename(entry.backup, entry.destination, ignored);
        }
        throw;
    }
}

void verify_bundle(const Build& build, const fs::path& staged) {
    fs::path required;
    if (build.format == "web") required = staged / "index.html";
    if (build.format == "xcframework") required = staged / "Info.plist";
    if (build.format == "app") required = staged / "Contents/MacOS" / staged.stem();
    if (!required.empty() && (!fs::is_regular_file(required) || fs::file_size(required) == 0))
        throw std::runtime_error("incomplete " + build.format + " bundle, missing " + required.filename().string());
}

void print_plan(const std::vector<Build>& builds, bool dry_run) {
    for (const auto& build : builds) {
        std::cout << build.target << " (" << build.format << ") -> " << build.artifact.string() << '\n';
        if (!dry_run) continue;
        for (const auto& step : build.steps) {
            std::cout << "  " << operation_name(step.operation) << " " << obs::json_quote(step.subject.value);
            if (step.operation != Operation::Write) {
                for (const auto& arg : step.args) std::cout << " " << obs::json_quote(arg.value);
            }
            std::cout << '\n';
        }
    }
}

} // namespace

int run_package(const Arguments& args, const fs::path& executable) {
    if (std::ranges::find(args, "--help") != args.end() || std::ranges::find(args, "-h") != args.end()) {
        std::cout << usage;
        return 0;
    }
    const auto options = parse(args);
    const auto builds = plan(options, executable.parent_path());
    const auto json = manifest(options, builds);
    if (!options.dry_run) {
        fs::create_directories(options.out);
        const ScratchDirectory staging(options.out);
        std::vector<Publication> publications;
        for (const auto& build : builds) {
            for (const auto& step : build.steps) {
                const int status = execute(step, staging.path(), executable);
                if (status != 0) return status;
            }
            const fs::path staged_path = resolve({build.staged, true}, staging.path());
            verify_bundle(build, staged_path);
            publications.push_back({staged_path, build.artifact, build.directory_artifact});
        }
        const auto staged_manifest = staging.path() / "package-manifest.json";
        write_file(staged_manifest, json);
        publications.push_back({staged_manifest, options.out / staged_manifest.filename()});
        publish(publications, options.out, staging.path());
    }
    if (options.json) std::cout << json;
    else print_plan(builds, options.dry_run);
    return 0;
}

} // namespace kova::ui_tool
