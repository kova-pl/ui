#include "kova_client.hpp"

#include "analysis_schema.hpp"
#include "kova/common/sha256.hpp"
#include "kova/obs/agent_stream.hpp"
#include "kova/runtime/sdk_process.h"
#include "kova/sema/json.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#include <mach-o/dyld.h>
#else
extern char** environ;
#endif
#endif

namespace kova::ui_tool {
namespace fs = std::filesystem;

fs::path executable_directory(const char* argv0) {
    fs::path executable;
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length && length < buffer.size()) executable = buffer.substr(0, length);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (size && _NSGetExecutablePath(buffer.data(), &size) == 0) executable = buffer.c_str();
#else
    std::error_code error;
    executable = fs::read_symlink("/proc/self/exe", error);
#endif
    if (executable.empty()) executable = argv0;
    return fs::weakly_canonical(executable).parent_path();
}

std::string read_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    output.close();
    if (!output) throw std::runtime_error("cannot write " + path.string());
}

ScratchDirectory::ScratchDirectory(const fs::path& parent) {
    std::random_device random;
    for (int attempt = 0; attempt < 32; ++attempt) {
        auto candidate = parent / ("kova-ui-" + std::to_string(random()) + "-" + std::to_string(random()));
        if (fs::create_directory(candidate)) {
            path_ = std::move(candidate);
            return;
        }
    }
    throw std::runtime_error("cannot create kova-ui scratch directory");
}

ScratchDirectory::~ScratchDirectory() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
}

#if defined(_WIN32)
namespace {

bool is_batch_extension(const std::wstring& name) {
    const auto dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    const auto extension = name.substr(dot);
    return _wcsicmp(extension.c_str(), L".bat") == 0 || _wcsicmp(extension.c_str(), L".cmd") == 0;
}

std::optional<std::wstring> resolve_batch_script(const fs::path& executable) {
    const auto name = executable.wstring();
    if (name.empty() || name.find(L'"') != std::wstring::npos) return std::nullopt;
    std::wstring buffer(32768, L'\0');
    wchar_t* filename = nullptr;
    const auto search = [&](const wchar_t* extension) -> std::optional<std::wstring> {
        const auto length = SearchPathW(nullptr, name.c_str(), extension, static_cast<DWORD>(buffer.size()),
                                        buffer.data(), &filename);
        if (length == 0 || length >= buffer.size()) return std::nullopt;
        return std::wstring(buffer.data(), length);
    };
    if (const auto explicit_name = search(nullptr); explicit_name && is_batch_extension(*explicit_name))
        return explicit_name;
    if (search(L".exe")) return std::nullopt;
    for (const auto* extension : {L".bat", L".cmd"}) {
        if (const auto found = search(extension); found && is_batch_extension(*found)) return found;
    }
    return std::nullopt;
}

std::wstring widen_utf8(const std::string& text) {
    if (text.empty()) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                            static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) throw std::runtime_error("invalid UTF-8 argument");
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

bool append_batch_argument(std::wstring& line, const std::wstring& argument, bool leading_space = true) {
    if (argument.find_first_of(L"\"%!\r\n") != std::wstring::npos) return false;
    if (leading_space) line += L' ';
    line += L"\"" + argument + L"\"";
    return true;
}

void append_windows_argument(std::wstring& line, const std::wstring& argument) {
    if (!line.empty()) line += L' ';
    line += L'"';
    for (auto it = argument.begin();; ++it) {
        size_t slashes = 0;
        while (it != argument.end() && *it == L'\\') {
            ++slashes;
            ++it;
        }
        if (it == argument.end()) {
            line.append(slashes * 2, L'\\');
            break;
        }
        if (*it == L'"') line.append(slashes * 2 + 1, L'\\');
        else line.append(slashes, L'\\');
        line += *it;
    }
    line += L'"';
}

ProcessOutput spawn_and_capture(const std::wstring& application, std::wstring line, const fs::path& cwd,
                                const ProcessOutput& failure) {
    if (line.size() >= 32767) return failure;
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE child_io[3] = {INVALID_HANDLE_VALUE, nullptr, nullptr};
    HANDLE readers[2] = {nullptr, nullptr};
    const auto close = [](HANDLE& handle) {
        if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        handle = nullptr;
    };
    const auto cleanup = [&] {
        for (auto& handle : child_io) close(handle);
        for (auto& handle : readers) close(handle);
    };
    child_io[0] = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (child_io[0] == INVALID_HANDLE_VALUE) return failure;
    for (int i = 0; i < 2; ++i) {
        if (!CreatePipe(&readers[i], &child_io[i + 1], &inherit, 0) ||
            !SetHandleInformation(readers[i], HANDLE_FLAG_INHERIT, 0)) {
            cleanup();
            return failure;
        }
    }
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<char> attribute_storage(attribute_size);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = child_io[0];
    startup.StartupInfo.hStdOutput = child_io[1];
    startup.StartupInfo.hStdError = child_io[2];
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attribute_size)) {
        cleanup();
        return failure;
    }
    PROCESS_INFORMATION info{};
    BOOL started = FALSE;
    if (UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, child_io,
                                  sizeof(child_io), nullptr, nullptr)) {
        const auto directory = cwd.wstring();
        started = CreateProcessW(application.c_str(), line.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                 nullptr, directory.empty() ? nullptr : directory.c_str(), &startup.StartupInfo,
                                 &info);
    }
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    for (int i = 0; i < 3; ++i) close(child_io[i]);
    if (!started) {
        cleanup();
        return failure;
    }
    CloseHandle(info.hThread);

    std::string captured[2];
    std::thread drain([&] {
        char buffer[4096];
        DWORD count = 0;
        while (ReadFile(readers[1], buffer, sizeof(buffer), &count, nullptr) && count) captured[1].append(buffer, count);
    });
    {
        char buffer[4096];
        DWORD count = 0;
        while (ReadFile(readers[0], buffer, sizeof(buffer), &count, nullptr) && count) captured[0].append(buffer, count);
    }
    drain.join();
    WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    cleanup();
    return {static_cast<int>(code), std::move(captured[0]), std::move(captured[1])};
}

ProcessOutput run_batch_script(const std::wstring& script, const std::string& display, const Arguments& args,
                               const fs::path& cwd) {
    const ProcessOutput failure{126, {}, "kova-ui: cannot run " + display + "\n"};
    std::wstring system(MAX_PATH, L'\0');
    auto length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    if (length >= system.size()) {
        system.resize(length + 1);
        length = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
    }
    if (length == 0 || length >= system.size()) return failure;
    system.resize(length);
    const auto cmd = system + L"\\cmd.exe";

    std::wstring line;
    append_windows_argument(line, cmd);
    line += L" /d /v:off /s /c \"";
    try {
        if (!append_batch_argument(line, script, false)) return failure;
        for (const auto& arg : args) {
            if (!append_batch_argument(line, widen_utf8(arg))) return failure;
        }
    } catch (const std::exception&) {
        return failure;
    }
    line += L"\"";
    return spawn_and_capture(cmd, std::move(line), cwd, failure);
}

} // namespace
#endif

ProcessOutput run_process(const fs::path& executable, const Arguments& args, const fs::path& cwd) {
    const auto program = executable.string();
#if defined(_WIN32)
    if (const auto script = resolve_batch_script(executable)) return run_batch_script(*script, program, args, cwd);
#endif
    const auto directory = cwd.string();
    std::vector<const char*> argv{program.c_str()};
    for (const auto& arg : args) argv.push_back(arg.c_str());
    argv.push_back(nullptr);
    struct Capture {
        kova_process_output_t output{};
        ~Capture() { kova_process_output_destroy(&output); }
    } capture;
    if (kova_process_run_at(argv.data(), cwd.empty() ? nullptr : directory.c_str(),
                            SIZE_MAX, 0, nullptr, &capture.output) != 0) {
        return {126, {}, "kova-ui: cannot run " + program + "\n"};
    }
    const auto copy = [](const kova_process_bytes_t& bytes) {
        return bytes.len ? std::string(reinterpret_cast<const char*>(bytes.data), bytes.len) : std::string{};
    };
    const auto& output = capture.output;
    return {output.signal_num ? 128 + output.signal_num : static_cast<int>(output.exit_code),
            copy(output.stdout_bytes), copy(output.stderr_bytes)};
}

namespace {

fs::path resolve_executable(const fs::path& executable) {
    if (executable.empty() || executable.has_parent_path()) return executable;
#if defined(_WIN32)
    std::wstring buffer(32768, L'\0');
    const auto name = executable.wstring();
    const auto length = SearchPathW(nullptr, name.c_str(), L".exe",
                                    static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (length == 0 || length >= buffer.size()) return executable;
    return fs::path(buffer.data(), buffer.data() + length);
#else
    const auto* path = std::getenv("PATH");
    if (!path) return executable;
    std::string_view entries(path);
    for (;;) {
        const auto separator = entries.find(':');
        const auto entry = entries.substr(0, separator);
        const auto candidate = (entry.empty() ? fs::path(".") : fs::path(entry)) / executable;
        std::error_code error;
        if (fs::is_regular_file(candidate, error) && ::access(candidate.c_str(), X_OK) == 0)
            return candidate;
        if (separator == std::string_view::npos) break;
        entries.remove_prefix(separator + 1);
    }
    return executable;
#endif
}

} // namespace

KovaClient::KovaClient(const fs::path& tool_directory) : tool_directory_(tool_directory) {
    if (const auto* env = std::getenv("KOVA_BIN"); env && *env) {
        executable_ = resolve_executable(env);
        return;
    }
    constexpr auto compiler =
#if defined(_WIN32)
        "kova.exe";
#else
        "kova";
#endif
    executable_ = tool_directory / compiler;
    if (fs::is_regular_file(executable_)) return;
#ifdef KOVA_UI_DEFAULT_KOVA_BIN
    executable_ = resolve_executable(KOVA_UI_DEFAULT_KOVA_BIN);
    if (fs::is_regular_file(executable_)) return;
#endif
    executable_ = resolve_executable(compiler);
}

std::vector<fs::path> KovaClient::ui_library_roots() const {
    std::vector<fs::path> roots;
    if (tool_directory_.filename() == "bin") roots.push_back(tool_directory_.parent_path() / "x/ui");
    if (executable_.has_parent_path()) {
        std::error_code error;
        const auto compiler_root = fs::weakly_canonical(executable_, error).parent_path().parent_path();
        if (!error && fs::is_directory(compiler_root / "std", error)) roots.push_back(compiler_root / "x/ui");
    }
#ifdef KOVA_UI_SOURCE_ROOT
    roots.push_back(fs::path(KOVA_UI_SOURCE_ROOT) / "x/ui");
#endif
    return roots;
}

ProcessOutput KovaClient::run(const Arguments& args) const {
    return run_process(executable_, args);
}

namespace {

std::optional<std::vector<int64_t>> legacy_ui_sources(const fs::path& output,
                                                       const fs::path& entry,
                                                       const fs::path& compiler) {
    try {
        const auto bytes = read_file(output);
        const auto document = sema::JsonReader(bytes).read();
        if (!is_analysis_v1(document.at("schema").text())) return std::nullopt;
        // Some compilers omit the bundled marker when resolving a library
        // from the source checkout. Match the canonical path and file digest.
        std::vector<fs::path> roots{
            fs::weakly_canonical(compiler).parent_path().parent_path(),
            executable_directory("kova-ui").parent_path(),
        };
#ifdef KOVA_UI_SOURCE_ROOT
        roots.emplace_back(KOVA_UI_SOURCE_ROOT);
#endif
        const auto directory = fs::is_directory(entry) ? entry : entry.parent_path();
        std::vector<int64_t> ids;
        for (const auto& source : document.at("sources").items()) {
            const auto id = source.at("id").number<int64_t>();
            const auto package = source.at("package").text();
            if (!id || (package != "x.ui" && package != "x.ui.gpu_view") ||
                source.at("from_dependency").flag() ||
                source.at("from_bundled").is_bool()) continue;
            std::error_code error;
            const auto path = fs::canonical(directory / source.at("path").text(), error);
            if (error) continue;
            for (const auto& root : roots) {
                const bool gpu_view = package == "x.ui.gpu_view";
                const auto library = fs::canonical(root / (gpu_view ? "x/ui/gpu_view.kova" : "x/ui"), error);
                if (error) continue;
                const auto relative = path.lexically_relative(library);
                if (gpu_view ? path != library : relative.empty() || *relative.begin() == "..") continue;
                if (common::sha256_hex(read_file(path)) == source.at("content_sha256").text()) {
                    ids.push_back(*id);
                    break;
                }
            }
        }
        if (!ids.empty()) return ids;
    } catch (const std::runtime_error&) {
        // Let the lowerer report malformed analysis.
    }
    return std::nullopt;
}

} // namespace

ProcessOutput KovaClient::check(const fs::path& entry, const fs::path& output,
                                std::string_view target, std::string_view filter, bool json) const {
    fs::remove(output);
    Arguments args{"check", entry.string(), "--emit-analysis=" + output.string()};
    if (!target.empty()) args.push_back("--target=" + std::string(target));
    if (!filter.empty()) args.push_back("--analysis-filter=" + std::string(filter));
    if (json) args.emplace_back("--format=json");
    auto result = run(args);
    if (result.status == 0 && fs::is_regular_file(output)) {
        result.legacy_bundled_sources = legacy_ui_sources(output, entry, executable_);
        result.trusted_ui_sources = trusted_ui_sources(entry, output);
    }
    return result;
}

bool KovaClient::verify_bundled_ui_source(const fs::path& entry, const sema::Json& source) const {
    if (!source.at("id").number<int64_t>() || source.at("package").text() != "x.ui" ||
        source.at("from_dependency").flag()) return false;

    // Some Stage-1 exports include the source path and digest but omit the
    // bundled marker. Verify against the compiler library or this checkout.
    std::error_code error;
    const auto directory = fs::is_directory(entry) ? entry : entry.parent_path();
    const auto path = fs::canonical(directory / source.at("path").text(), error);
    if (error) return false;
    const auto compiler = fs::weakly_canonical(executable_, error);
    std::vector<fs::path> roots;
    if (!error) roots.push_back(compiler.parent_path().parent_path());
#ifdef KOVA_UI_SOURCE_ROOT
    roots.emplace_back(KOVA_UI_SOURCE_ROOT);
#endif
    for (const auto& root : roots) {
        const auto library = fs::canonical(root / "x/ui", error);
        if (error) continue;
        const auto relative = path.lexically_relative(library);
        if (relative.empty() || *relative.begin() == ".." || !fs::is_regular_file(path, error)) continue;
        return common::sha256_hex(read_file(path)) == source.at("content_sha256").text();
    }
    return false;
}

std::vector<int64_t> KovaClient::verified_ui_sources(const fs::path& entry,
                                                     std::string_view analysis) const {
    const auto document = sema::JsonReader(analysis).read();
    // A separately built compiler may resolve kova-ui's extension while
    // reporting it as an ordinary source. Verify provenance against the
    // installed or build-tree UI package and the compiler's content hash.
    std::vector<fs::path> libraries;
    for (const auto& root : {fs::weakly_canonical(executable_).parent_path().parent_path(),
                             executable_directory("kova-ui").parent_path(),
                             fs::path(KOVA_UI_SOURCE_ROOT)}) {
        std::error_code error;
        auto library = fs::canonical(root / "x/ui", error);
        if (!error) libraries.push_back(std::move(library));
    }
    const auto directory = fs::absolute(fs::is_directory(entry) ? entry : entry.parent_path());
    std::vector<int64_t> verified;
    for (const auto& source : document.at("sources").items()) {
        const auto id = source.at("id").number<int64_t>();
        if (!id || source.at("package").text() != "x.ui" || source.at("from_dependency").flag()
            || source.at("from_bundled").flag()) continue;
        const auto filename = fs::path(source.at("path").text());
        for (auto base = directory;; base = base.parent_path()) {
            std::error_code error;
            const auto path = fs::canonical(base / filename, error);
            if (!error && fs::is_regular_file(path, error) && std::ranges::any_of(libraries, [&](const auto& library) {
                const auto relative = path.lexically_relative(library);
                return !relative.empty() && *relative.begin() != ".." && relative != ".";
            }) && common::sha256_hex(read_file(path)) == source.at("content_sha256").text()) {
                verified.push_back(*id);
                break;
            }
            if (filename.is_absolute() || base == base.parent_path()) break;
        }
    }
    return verified;
}

struct KovaAnalysisWorker::Session {
    using Clock = std::chrono::steady_clock;
    uint64_t id = 0;
    std::string pending;

#if defined(_WIN32)
    HANDLE child = nullptr, input = nullptr, output = nullptr, write_event = nullptr;

    HANDLE open_stdin(SECURITY_ATTRIBUTES& inherit) {
        static std::atomic<uint64_t> sequence = 0;
        const auto name = L"\\\\.\\pipe\\kova-analysis-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));
        const auto writer = CreateNamedPipeW(name.c_str(),
            PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 4096, 0, 0, nullptr);
        if (writer == INVALID_HANDLE_VALUE) return nullptr;
        input = writer;
        write_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!write_event) return nullptr;
        // Opening the client end also connects the new pipe instance.
        const auto reader = CreateFileW(name.c_str(), GENERIC_READ, 0, &inherit, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        return reader == INVALID_HANDLE_VALUE ? nullptr : reader;
    }

    bool start(const fs::path& compiler) {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        const auto child_read = open_stdin(inherit);
        HANDLE child_write = nullptr;
        const auto child_error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        bool ready = child_error != INVALID_HANDLE_VALUE && child_read &&
            CreatePipe(&output, &child_write, &inherit, 0) &&
            SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0);
        if (ready) {
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdInput = child_read;
            startup.hStdOutput = child_write;
            startup.hStdError = child_error;
            PROCESS_INFORMATION process{};
            auto command = L"\"" + compiler.wstring() + L"\" check --analysis-worker";
            ready = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, 0,
                                   nullptr, nullptr, &startup, &process);
            if (ready) {
                child = process.hProcess;
                CloseHandle(process.hThread);
            }
        }
        if (child_read) CloseHandle(child_read);
        if (child_write) CloseHandle(child_write);
        if (child_error != INVALID_HANDLE_VALUE) CloseHandle(child_error);
        return ready;
    }

    ~Session() {
        if (input) CloseHandle(input);
        if (output) CloseHandle(output);
        if (write_event) CloseHandle(write_event);
        if (child) {
            if (WaitForSingleObject(child, 100) == WAIT_TIMEOUT) {
                TerminateProcess(child, 1);
                WaitForSingleObject(child, INFINITE);
            }
            CloseHandle(child);
        }
    }

    bool send(std::string_view request, Clock::time_point deadline) {
        while (!request.empty()) {
            if (Clock::now() >= deadline) return false;
            OVERLAPPED operation{};
            operation.hEvent = write_event;
            if (!ResetEvent(write_event)) return false;
            DWORD sent = 0;
            const auto size = static_cast<DWORD>(std::min<size_t>(request.size(), 4096));
            if (!WriteFile(input, request.data(), size, nullptr, &operation)) {
                if (GetLastError() != ERROR_IO_PENDING) return false;
                const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
                const auto timeout = static_cast<DWORD>(std::clamp<int64_t>(remaining.count(), 0, INFINITE - 1));
                if (WaitForSingleObject(write_event, timeout) != WAIT_OBJECT_0) {
                    CancelIoEx(input, &operation);
                    // Drain completion before releasing the request buffer and OVERLAPPED.
                    GetOverlappedResult(input, &operation, &sent, TRUE);
                    return false;
                }
            }
            if (!GetOverlappedResult(input, &operation, &sent, FALSE) || sent == 0) return false;
            request.remove_prefix(sent);
        }
        return true;
    }

    bool receive(Clock::time_point deadline) {
        char buffer[4096];
        while (Clock::now() < deadline) {
            DWORD ready = 0;
            if (!PeekNamedPipe(output, nullptr, 0, nullptr, &ready, nullptr)) return false;
            if (ready) {
                DWORD received = 0;
                if (!ReadFile(output, buffer, std::min<DWORD>(ready, sizeof(buffer)), &received, nullptr) ||
                    received == 0) return false;
                pending.append(buffer, received);
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }
#else
    pid_t child = -1;
    int channel = -1;

    bool start(const fs::path& compiler) {
        int io[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, io) != 0) return false;
        channel = io[0];
        bool ready = fcntl(channel, F_SETFL, O_NONBLOCK) == 0 &&
                     fcntl(channel, F_SETFD, FD_CLOEXEC) == 0;
#if defined(__APPLE__)
        const int no_sigpipe = 1;
        ready = ready && setsockopt(channel, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) == 0;
#endif
        posix_spawn_file_actions_t actions;
        if (ready && posix_spawn_file_actions_init(&actions) == 0) {
            ready = posix_spawn_file_actions_addclose(&actions, channel) == 0 &&
                posix_spawn_file_actions_adddup2(&actions, io[1], STDIN_FILENO) == 0 &&
                posix_spawn_file_actions_adddup2(&actions, io[1], STDOUT_FILENO) == 0 &&
                posix_spawn_file_actions_addclose(&actions, io[1]) == 0 &&
                posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0;
            if (ready) {
                auto program = compiler.string();
                char check[] = "check", worker[] = "--analysis-worker";
                char* argv[] = {program.data(), check, worker, nullptr};
#if defined(__APPLE__)
                auto** environment = *_NSGetEnviron();
#else
                auto** environment = environ;
#endif
                ready = posix_spawnp(&child, program.c_str(), &actions, nullptr, argv, environment) == 0;
                if (!ready) child = -1;
            }
            posix_spawn_file_actions_destroy(&actions);
        } else {
            ready = false;
        }
        close(io[1]);
        return ready;
    }

    ~Session() {
        if (channel >= 0) close(channel);
        if (child > 0) {
            // A failed or unresponsive worker must never block fallback.
            if (waitpid(child, nullptr, WNOHANG) == 0) kill(child, SIGKILL);
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }

    bool wait_for(short events, Clock::time_point deadline) const {
        pollfd descriptor{channel, events, 0};
        for (;;) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining.count() <= 0) return false;
            const auto status = poll(&descriptor, 1, static_cast<int>(remaining.count()));
            if (status < 0 && errno == EINTR) continue;
            return status > 0 && (descriptor.revents & events);
        }
    }

    bool send(std::string_view request, Clock::time_point deadline) {
        while (!request.empty() && wait_for(POLLOUT, deadline)) {
#if defined(__APPLE__)
            const auto sent = ::send(channel, request.data(), request.size(), 0);
#else
            const auto sent = ::send(channel, request.data(), request.size(), MSG_NOSIGNAL);
#endif
            if (sent < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (sent <= 0) return false;
            request.remove_prefix(static_cast<size_t>(sent));
        }
        return request.empty();
    }

    bool receive(Clock::time_point deadline) {
        char buffer[4096];
        while (wait_for(POLLIN, deadline)) {
            const auto received = recv(channel, buffer, sizeof(buffer), 0);
            if (received < 0 && (errno == EINTR || errno == EAGAIN)) continue;
            if (received <= 0) return false;
            pending.append(buffer, static_cast<size_t>(received));
            return true;
        }
        return false;
    }
#endif

    std::string exchange(std::string_view request, std::chrono::milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        if (!send(request, deadline)) return {};
        constexpr size_t max_line = 16 * 1024 * 1024;
        while (pending.size() < max_line) {
            if (const auto newline = pending.find('\n'); newline != std::string::npos) {
                auto line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                return line;
            }
            if (!receive(deadline)) break;
        }
        return {};
    }
};

std::vector<int64_t> KovaClient::trusted_ui_sources(const fs::path& entry, const fs::path& analysis) const {
    sema::Json document;
    try {
        document = sema::JsonReader(read_file(analysis)).read();
    } catch (const std::runtime_error&) {
        return {}; // Let the lowerer report invalid analysis.
    }
    if (!is_analysis_v1(document.at("schema").text())) return {};
    const auto directory = fs::is_directory(entry) ? entry : entry.parent_path();
    std::vector<fs::path> roots{
        fs::weakly_canonical(executable()).parent_path().parent_path(),
        executable_directory("kova-ui").parent_path(),
    };
#ifdef KOVA_UI_SOURCE_ROOT
    roots.emplace_back(KOVA_UI_SOURCE_ROOT);
#endif
    struct Library {
        fs::path path;
        bool file = false;
    };
    std::vector<Library> libraries;
    for (const auto& root : roots) {
        std::error_code error;
        const auto library = fs::canonical(root / "x/ui", error);
        if (!error) libraries.push_back({library, false});
        const auto gpu_view = fs::canonical(root / "x/ui/gpu_view.kova", error);
        if (!error) libraries.push_back({gpu_view, true});
    }

    // Separately installed UI sources may lack kova's bundled marker.
    // Confirm the source path and content before recognizing built-in builders.
    std::vector<int64_t> bundled;
    for (const auto& source : document.at("sources").items()) {
        const auto id = source.at("id").number<int64_t>();
        const auto package = source.at("package").text();
        if (!id || (package != "x.ui" && package != "x.ui.gpu_view") ||
            source.at("from_dependency").flag()) continue;
        std::error_code error;
        const auto path = fs::canonical(directory / source.at("path").text(), error);
        if (error) continue;
        for (const auto& library : libraries) {
            if (package == "x.ui.gpu_view") {
                if (!library.file || path != library.path) continue;
            } else {
                if (library.file) continue;
                const auto relative = path.lexically_relative(library.path);
                if (relative.empty() || *relative.begin() == "..") continue;
            }
            if (common::sha256_hex(read_file(path)) == source.at("content_sha256").text()) {
                bundled.push_back(*id);
                break;
            }
        }
    }
    return bundled;
}

KovaAnalysisWorker::KovaAnalysisWorker(const KovaClient& client, std::chrono::milliseconds timeout)
    : client_(client), timeout_(timeout) {}
KovaAnalysisWorker::~KovaAnalysisWorker() = default;

ProcessOutput KovaAnalysisWorker::check(const fs::path& entry, const fs::path& output,
                                         std::string_view filter, const SourceOverlays& overlays,
                                         const std::vector<fs::path>& changed, bool referenced_contracts) {
    const auto check_with_legacy_views = [&](const auto& analyze) {
        auto result = analyze(output, filter);
        if (result.status != 0 || (filter != "x.ui.view" && filter != "x.ui.view,x.ui.state") ||
            !fs::is_regular_file(output)) return result;
        try {
            const auto bytes = read_file(output);
            const auto document = sema::JsonReader(bytes).read();
            if (!is_analysis_v1(document.at("schema").text()) ||
                !document.at("functions").is_array() ||
                !document.at("functions").items().empty()) return result;

            // Keep the qualified export (including state roots) unless the
            // retry actually recovers legacy built-in function annotations.
            const ScratchDirectory scratch;
            const auto alternate = scratch.path() / "analysis.json";
            auto retry = analyze(alternate, "view");
            if (retry.status != 0 || !fs::is_regular_file(alternate)) return result;
            const auto legacy_bytes = read_file(alternate);
            const auto legacy = sema::JsonReader(legacy_bytes).read();
            const auto bare_view = [](const auto& function) {
                return std::ranges::any_of(function.at("annotations").items(), [](const auto& annotation) {
                    return annotation.at("name").text() == "view" && annotation.at("qualified_name").text() == "view";
                });
            };
            if (!is_analysis_v1(legacy.at("schema").text()) ||
                !std::ranges::any_of(legacy.at("functions").items(), bare_view)) return result;

            auto legacy_sources = client_.verified_ui_sources(entry, legacy_bytes);
            legacy_sources.insert(legacy_sources.end(), retry.trusted_ui_sources.begin(),
                                  retry.trusted_ui_sources.end());
            if (retry.legacy_bundled_sources) {
                legacy_sources.insert(legacy_sources.end(), retry.legacy_bundled_sources->begin(),
                                      retry.legacy_bundled_sources->end());
            }
            std::sort(legacy_sources.begin(), legacy_sources.end());
            legacy_sources.erase(std::unique(legacy_sources.begin(), legacy_sources.end()),
                                 legacy_sources.end());
            retry.legacy_bundled_sources = std::move(legacy_sources);
            write_file(output, legacy_bytes);
            retry.legacy_bare_views = true;
            return retry;
        } catch (const std::runtime_error&) {
            // Let the lowerer report invalid analysis.
        }
        return result;
    };

    const auto one_shot = [&](const fs::path& report, std::string_view annotations) {
        return client_.check(entry, report, {}, annotations);
    };
    // The worker takes a source file as its entry.
    if (fs::is_directory(entry)) return check_with_legacy_views(one_shot);
    if (!session_ && !unavailable_) {
        session_ = std::make_unique<Session>();
        if (!session_->start(client_.executable())) {
            session_.reset();
            unavailable_ = true;
        }
    }
    const auto analyze = [&](const fs::path& report, std::string_view annotations) -> ProcessOutput {
        if (!session_) return one_shot(report, annotations);
        fs::remove(report);
        using obs::JsonValue;
        JsonValue::Object sources;
        for (const auto& [path, text] : overlays)
            sources.emplace_back(fs::absolute(path).string(), JsonValue::string(text));
        JsonValue::Array invalidated;
        for (const auto& path : changed)
            invalidated.push_back(JsonValue::string(fs::absolute(path).string()));
        const auto output_path = fs::absolute(report).string();
        const auto id = ++session_->id;
        JsonValue::Object fields{{"id", JsonValue::integer(id)},
            {"entry", JsonValue::string(fs::absolute(entry).string())},
            {"filter", JsonValue::string(std::string(annotations))}, {"output", JsonValue::string(output_path)},
            {"overlays", JsonValue::object(std::move(sources))}, {"changed", JsonValue::array(std::move(invalidated))}};
        if (referenced_contracts) fields.emplace_back("referenced_contracts", JsonValue::boolean(true));
        const auto request = JsonValue::object(std::move(fields));
        const auto line = session_->exchange(request.serialize() + '\n', timeout_);
        try {
            const auto response = sema::JsonReader(line).read();
            const auto ok = response.at("ok");
            if (response.at("id").number<uint64_t>() == id && ok.is_bool()) {
                if (!ok.flag())
                    return {1, {}, line + '\n'};
                if (response.at("output").text() == output_path && fs::is_regular_file(report)) {
                    ProcessOutput result{0, {}, {}};
                    result.trusted_ui_sources = client_.trusted_ui_sources(entry, report);
                    result.legacy_bundled_sources = legacy_ui_sources(report, entry, client_.executable());
                    return result;
                }
            }
        } catch (const std::runtime_error&) {
            // Older compilers may print usage instead of an NDJSON response.
        }
        session_.reset();
        unavailable_ = true;
        return one_shot(report, annotations);
    };
    return check_with_legacy_views(analyze);
}

} // namespace kova::ui_tool
