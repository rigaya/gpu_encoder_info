#include "probe_process.h"
#include "text_encoding.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#include <atomic>
#include <sstream>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr size_t protocol_line_limit = 64 * 1024;
constexpr size_t protocol_size_limit = 1024 * 1024;
constexpr size_t log_tail_limit = 8 * 1024;
constexpr auto exit_grace = 250ms;
constexpr auto poll_interval = 10ms;
using Buffer = std::array<char, 8192>;

bool valid_stage(const Json& value) {
    return value == "load_library" || value == "enumerate" || value == "open_device"
        || value == "session_open" || value == "encoder_init" || value == "encode" || value == "drain";
}

bool text_fields(const Json& item, std::initializer_list<const char*> fields, bool nullable = false) {
    return std::all_of(fields.begin(), fields.end(), [&](const char* key) {
        const auto it = item.find(key);
        return it != item.end() && (it->is_string() || (nullable && it->is_null()));
    });
}

bool count_field(const Json& item, const char* key, bool nullable = false) {
    const auto it = item.find(key);
    return it != item.end() && (it->is_number_unsigned()
        || (it->is_number_integer() && *it >= 0) || (nullable && it->is_null()));
}

bool valid_device(const Json& device) {
    return count_field(device, "encoder_device_index")
        && text_fields(device, {"pci_bdf", "luid", "drm_render_node"}, true);
}

bool valid_terminal(const Json& row, std::string_view type) {
    const auto build = row.find("build");
    const auto failure = row.find("failure");
    if (build == row.end() || !text_fields(*build, {"encoder", "version", "rev"})
        || failure == row.end()) {
        return false;
    }
    if (!failure->is_null()) {
        if (!text_fields(*failure, {"reason"}) || !text_fields(*failure, {"api", "message", "module", "symbol"}, true)
            || !failure->contains("stage") || !(failure->at("stage").is_null() || valid_stage(failure->at("stage")))
            || !failure->contains("code") || !(failure->at("code").is_null() || failure->at("code").is_number_integer())) {
            return false;
        }
    }
    if (type == "result") {
        const auto device = row.find("device");
        const auto warnings = row.find("warnings");
        return text_fields(row, {"codec", "backend_requested", "backend_used"}, true)
            && text_fields(row, {"status"})
            && count_field(row, "frames") && count_field(row, "bytes")
            && device != row.end() && (device->is_null() || valid_device(*device))
            && warnings != row.end() && warnings->is_array()
            && std::all_of(warnings->begin(), warnings->end(), [](const Json& warning) {
                const auto code = warning.find("code");
                return text_fields(warning, {"api", "message"}, true)
                    && code != warning.end() && (code->is_number_integer() || code->is_null());
            });
    }
    const auto devices = row.find("devices");
    if (devices == row.end() || !devices->is_array()) {
        return false;
    }
    if (type == "inventory") {
        return std::all_of(devices->begin(), devices->end(), [](const Json& device) {
            const auto integrated = device.find("integrated");
            return count_field(device, "cuda_index") && count_field(device, "total_mem_bytes", true)
                && text_fields(device, {"name", "pci_bdf", "uuid"}, true)
                && (integrated == device.end() || integrated->is_boolean() || integrated->is_null());
        });
    }
    return text_fields(row, {"backend"}) && std::all_of(devices->begin(), devices->end(), [](const Json& device) {
        return valid_device(device) && text_fields(device, {"name"}, true);
    });
}

class Capture {
public:
    explicit Capture(std::string_view expectedType) : expected_type(expectedType) {}

    void stdout_data(std::string_view bytes) {
        if (error) return;
        if (bytes.size() > protocol_size_limit - protocol_size) {
            error = "Child stdout exceeded the size limit";
            return;
        }
        protocol_size += bytes.size();
        while (!bytes.empty()) {
            const auto newline = bytes.find('\n');
            const auto fragment = bytes.substr(0, newline);
            if (fragment.size() > protocol_line_limit - line.size()) {
                error = "A child stdout line exceeded the size limit";
                return;
            }
            line.append(fragment);
            if (newline == std::string_view::npos) return;
            parse_line();
            if (error) return;
            line.clear();
            bytes.remove_prefix(newline + 1);
        }
    }

    void stderr_data(std::string_view bytes) {
        log_truncated |= bytes.size() > log_tail_limit - log_tail.size();
        if (bytes.size() >= log_tail_limit) {
            log_tail.assign(bytes.substr(bytes.size() - log_tail_limit));
            return;
        }
        if (log_truncated && log_tail.size() + bytes.size() > log_tail_limit) {
            log_tail.erase(0, log_tail.size() + bytes.size() - log_tail_limit);
        }
        log_tail.append(bytes);
    }

    bool incomplete_line() const { return !line.empty(); }

    Json stage;
    Json terminal;
    const char* error = nullptr;
    std::string log_tail;
    bool log_truncated = false;

private:
    void parse_line() {
        if (!terminal.is_null()) {
            error = "Child wrote to stdout after the final response";
            return;
        }
        auto row = Json::parse(line, nullptr, false);
        if (!row.is_object()) {
            error = "Child stdout was not newline-delimited JSON";
            return;
        }
        const auto protocol = row.find("protocol");
        if (protocol == row.end() || !protocol->is_number_integer() || *protocol != 1) {
            error = "Child protocol version did not match";
            return;
        }
        const auto type = row.find("type");
        if (type != row.end() && *type == "event") {
            const auto event = row.find("stage");
            if (event == row.end() || !valid_stage(*event)) {
                error = "Child returned an unknown stage";
                return;
            }
            stage = *event;
        } else if (type != row.end() && type->is_string()
            && type->get_ref<const std::string&>() == expected_type && valid_terminal(row, expected_type)) {
            terminal = std::move(row);
        } else {
            error = "Child response type or format did not match the request";
        }
    }

    std::string_view expected_type;
    size_t protocol_size = 0;
    std::string line;
};

struct NativeResult {
    const char* reason = nullptr;
    const char* api = nullptr;
    uint64_t code = 0;
    Json exit_code;
    Json signal;

    void native_failure(const char* why, const char* call, uint64_t number) {
        if (!reason) {
            reason = why;
            api = call;
            code = number;
        }
    }
};

Json failure_json(const char* reason, std::string_view message, const Capture& capture, const NativeResult& native = {}) {
    // ドライバーの標準エラーに不正な文字列が混ざっても、親のJSON出力を維持する。
    auto log = capture.log_tail.empty() ? Json(nullptr)
        : Json::parse(Json(capture.log_tail).dump(-1, ' ', false, Json::error_handler_t::replace));
    return {
        {"reason", reason}, {"stage", capture.stage}, {"message", message},
        {"api", native.api ? Json(native.api) : Json(nullptr)}, {"code", native.api ? Json(native.code) : Json(nullptr)},
        {"module", nullptr}, {"symbol", nullptr}, {"exit_code", native.exit_code}, {"signal", native.signal},
        {"stderr_tail", std::move(log)}, {"stderr_truncated", capture.log_truncated}
    };
}

#ifdef __linux__
std::string_view loader_detail(std::string_view line, std::string_view category) {
    if (line.substr(0, category.size()) == category) return line.substr(category.size());
    const auto found = line.find(category);
    if (found != std::string_view::npos && found >= 2 && line.substr(found - 2, 2) == ": ") {
        return line.substr(found + category.size());
    }
    return {};
}

Json linux_loader_failure(const Capture& capture, const NativeResult& native) {
    // glibcのローダーが診断を出して終了する場合に限り、子のstderrから不足している依存を特定する。
    if ((native.exit_code != 1 && native.exit_code != 127) || !capture.terminal.is_null()) return {};
    constexpr std::string_view library_suffix = ": cannot open shared object file";
    constexpr std::string_view undefined_symbol = "undefined symbol: ";
    constexpr std::string_view symbol_separator = ": undefined symbol: ";
    auto tail = std::string_view(capture.log_tail);
    while (!tail.empty()) {
        if (tail.back() == '\n') tail.remove_suffix(1);
        const auto previous_line = tail.rfind('\n');
        auto line = tail.substr(previous_line == std::string_view::npos ? 0 : previous_line + 1);
        tail = tail.substr(0, previous_line == std::string_view::npos ? 0 : previous_line);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

        constexpr std::string_view version_prefix = ": version `";
        constexpr std::string_view required_by = "' not found (required by ";
        const auto version_start = line.find(version_prefix);
        if (version_start != std::string_view::npos && line.back() == ')') {
            const auto request = line.substr(version_start + version_prefix.size());
            const auto delimiter = request.find(required_by);
            if (delimiter != std::string_view::npos && delimiter > 0 && delimiter + required_by.size() + 1 < request.size()) {
                const auto location = line.substr(0, version_start);
                const auto separator = location.rfind(": ");
                const auto library_path = separator == std::string_view::npos ? location : location.substr(separator + 2);
                const auto slash = library_path.rfind('/');
                const auto module = slash == std::string_view::npos ? library_path : library_path.substr(slash + 1);
                if (!module.empty()) {
                    const auto version = request.substr(0, delimiter);
                    const auto message = std::string(module) + " lacks " + std::string(version)
                        + " (required by " + std::string(request.substr(delimiter + required_by.size()));
                    auto failure = failure_json("library_load_failed", message, capture, native);
                    failure["module"] = module;
                    return failure;
                }
            }
        }

        // 版不足の終了コードはglibcの環境によって1の場合がある。従来の2分類は127に限る。
        if (native.exit_code != 127) continue;

        const auto library = loader_detail(line, "error while loading shared libraries: ");
        const auto suffix = library.find(library_suffix);
        if (suffix != std::string_view::npos && suffix > 0) {
            auto failure = failure_json("library_missing", "The child loader could not open a shared library", capture, native);
            failure["module"] = library.substr(0, suffix);
            return failure;
        }

        const auto detail = loader_detail(line, "symbol lookup error: ");
        const auto separator = detail.find(symbol_separator);
        std::string_view symbol, module;
        if (detail.substr(0, undefined_symbol.size()) == undefined_symbol) {
            symbol = detail.substr(undefined_symbol.size());
        } else if (separator != std::string_view::npos) {
            module = detail.substr(0, separator);
            symbol = detail.substr(separator + symbol_separator.size());
        }
        symbol = symbol.substr(0, symbol.find(", version "));
        if (!symbol.empty()) {
            auto failure = failure_json("symbol_missing", "The child loader could not resolve a symbol", capture, native);
            if (!module.empty()) failure["module"] = module;
            failure["symbol"] = symbol;
            return failure;
        }
    }
    return {};
}
#endif

#ifdef _WIN32
class Handle {
public:
    explicit Handle(HANDLE handle = nullptr) : handle(handle) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;

    HANDLE get() const { return handle; }
    explicit operator bool() const { return handle != nullptr && handle != INVALID_HANDLE_VALUE; }
    void reset(HANDLE next = nullptr) {
        if (*this) CloseHandle(handle);
        handle = next;
    }
private:
    HANDLE handle;
};

bool make_pipe(Handle& parent, Handle& child, bool parent_reads) {
    // 親側だけ非ブロッキングにし、子の標準入出力は通常のパイプとして扱う。
    static std::atomic<uint64_t> serial{0};
    std::basic_ostringstream<TCHAR> pipe_name;
    pipe_name << _T("\\\\.\\pipe\\gpu_encoder_info-") << GetCurrentProcessId() << _T('-') << serial.fetch_add(1);
    const auto name = pipe_name.str();
    parent.reset(CreateNamedPipe(name.c_str(),
        (parent_reads ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_NOWAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 65536, 65536, 0, nullptr));
    if (!parent) return false;
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    child.reset(CreateFile(name.c_str(), parent_reads ? GENERIC_WRITE : GENERIC_READ, 0, &inherit,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    return static_cast<bool>(child);
}

void append_quoted(tstring& command, tstring_view arg) {
    // WindowsのCランタイムが元の引数配列を復元できるように引用符と逆斜線を扱う。
    command += _T('"');
    size_t slashes = 0;
    for (const TCHAR character : arg) {
        if (character == _T('\\')) {
            ++slashes;
            continue;
        }
        command.append(character == _T('"') ? slashes * 2 + 1 : slashes, _T('\\'));
        command += character;
        slashes = 0;
    }
    command.append(slashes * 2, _T('\\'));
    command += _T('"');
}

bool drain_pipe(Handle& pipe, Capture& capture, bool protocol, NativeResult& native) {
    if (!pipe) return false;
    Buffer buffer;
    DWORD size = 0;
    if (ReadFile(pipe.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &size, nullptr)) {
        const std::string_view data(buffer.data(), size);
        if (protocol) capture.stdout_data(data);
        else capture.stderr_data(data);
        return size != 0;
    }
    const auto code = GetLastError();
    if (code == ERROR_NO_DATA) return false;
    if (code != ERROR_BROKEN_PIPE && code != ERROR_PIPE_NOT_CONNECTED && code != ERROR_HANDLE_EOF) {
        native.native_failure("crash", "ReadFile", code);
    }
    pipe.reset();
    return false;
}

NativeResult run_native(const std::filesystem::path& executable, const std::vector<std::string>& args,
    std::string_view input, Clock::time_point deadline, Capture& capture) {
    NativeResult result;
    tstring command;
    append_quoted(command, executable.native());
    for (const auto& arg : args) {
        const auto converted = from_utf8(arg);
        if (!arg.empty() && converted.empty()) {
            result.native_failure("spawn_failed", "MultiByteToWideChar", ERROR_NO_UNICODE_TRANSLATION);
            return result;
        }
        command += _T(' ');
        append_quoted(command, converted);
    }
    Handle in, out, err, childIn, childOut, childErr;
    if (!make_pipe(in, childIn, false) || !make_pipe(out, childOut, true) || !make_pipe(err, childErr, true)) {
        result.native_failure("spawn_failed", "CreateNamedPipeW/CreateFileW", GetLastError());
        return result;
    }

    Handle job(CreateJobObject(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        result.native_failure("spawn_failed", "CreateJobObjectW/SetInformationJobObject", GetLastError());
        return result;
    }

    // 標準入出力のハンドルだけ継承させ、他の実行中の子や親のハンドルを共有しない。
    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<std::max_align_t> storage((attributeBytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) {
        result.native_failure("spawn_failed", "InitializeProcThreadAttributeList", GetLastError());
        return result;
    }
    const auto release_attributes = [](auto* value) { DeleteProcThreadAttributeList(value); };
    const std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(release_attributes)>
        attributeOwner(attributes, release_attributes);
    HANDLE childHandles[] = {childIn.get(), childOut.get(), childErr.get()};
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        childHandles, sizeof(childHandles), nullptr, nullptr)) {
        result.native_failure("spawn_failed", "UpdateProcThreadAttribute", GetLastError());
        return result;
    }
    STARTUPINFOEX startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = childIn.get();
    startup.StartupInfo.hStdOutput = childOut.get();
    startup.StartupInfo.hStdError = childErr.get();
    startup.lpAttributeList = attributes;

    // 実行開始前にジョブに所属させ、子が先に子孫を起動する競合を防ぐ。
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcess(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
        &startup.StartupInfo, &processInfo)) {
        result.native_failure("spawn_failed", "CreateProcessW", GetLastError());
        return result;
    }
    const Handle process(processInfo.hProcess);
    const Handle thread(processInfo.hThread);
    childIn.reset();
    childOut.reset();
    childErr.reset();
    if (!AssignProcessToJobObject(job.get(), process.get())) {
        result.native_failure("spawn_failed", "AssignProcessToJobObject", GetLastError());
        TerminateProcess(process.get(), 1);
        WaitForSingleObject(process.get(), static_cast<DWORD>(exit_grace.count()));
        return result;
    }
    if (ResumeThread(thread.get()) == DWORD(-1)) {
        result.native_failure("spawn_failed", "ResumeThread", GetLastError());
        TerminateJobObject(job.get(), 1);
        WaitForSingleObject(process.get(), static_cast<DWORD>(exit_grace.count()));
        return result;
    }

    bool stopping = false;
    bool exited = false;
    for (;;) {
        if (!exited) {
            const auto state = WaitForSingleObject(process.get(), 0);
            if (state == WAIT_OBJECT_0) {
                DWORD code = 0;
                if (GetExitCodeProcess(process.get(), &code)) result.exit_code = code;
                else result.native_failure("crash", "GetExitCodeProcess", GetLastError());
                exited = true;
            } else if (state == WAIT_FAILED) {
                result.native_failure("crash", "WaitForSingleObject", GetLastError());
            }
        }
        const auto now = Clock::now();
        if (!stopping && (exited || capture.error || result.reason || now >= deadline)) {
            if (!exited && !capture.error && !result.reason) result.reason = "timeout";
            in.reset();
            TerminateJobObject(job.get(), 1);
            deadline = now + exit_grace;
            stopping = true;
        }
        if (stopping && (now >= deadline || (exited && !out && !err))) break;

        bool progress = drain_pipe(out, capture, true, result);
        progress |= drain_pipe(err, capture, false, result);
        if (in && !input.empty()) {
            DWORD written = 0;
            if (WriteFile(in.get(), input.data(), static_cast<DWORD>((std::min)(input.size(), size_t{8192})),
                &written, nullptr)) {
                input.remove_prefix(written);
                progress |= written != 0;
            } else {
                const auto code = GetLastError();
                if (code != ERROR_NO_DATA && code != ERROR_PIPE_BUSY) in.reset();
            }
        }
        if (input.empty()) in.reset();
        if (!progress) Sleep(static_cast<DWORD>(poll_interval.count()));
    }
    return result;
}

#else

class Descriptor {
public:
    explicit Descriptor(int fd = -1) : fd(fd) {}
    ~Descriptor() { reset(); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;

    int get() const { return fd; }
    explicit operator bool() const { return fd >= 0; }
    void reset(int next = -1) {
        if (*this) close(fd);
        fd = next;
    }
private:
    int fd;
};

bool make_pipe(Descriptor& parent, Descriptor& child, bool parent_reads) {
    int pipes[2];
    // 標準入力にソケットを使用し、子が先に終了してもSIGPIPEを呼び出し元へ届けない。
    const auto rc = parent_reads ? pipe2(pipes, O_CLOEXEC) : socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pipes);
    if (rc != 0) return false;
    parent.reset(pipes[0]);
    child.reset(pipes[1]);
    for (auto* end : {&parent, &child}) {
        // 呼び出し元が標準記述子を閉じていても、子の置き換えが他の端点に影響しないようにする。
        if (end->get() <= STDERR_FILENO) {
            const auto duplicate = fcntl(end->get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (duplicate < 0) return false;
            end->reset(duplicate);
        }
    }
    const auto flags = fcntl(parent.get(), F_GETFL);
    return flags >= 0 && fcntl(parent.get(), F_SETFL, flags | O_NONBLOCK) == 0;
}

bool drain_pipe(Descriptor& pipe, Capture& capture, bool protocol, NativeResult& native) {
    if (!pipe) return false;
    Buffer buffer;
    const auto size = read(pipe.get(), buffer.data(), buffer.size());
    if (size > 0) {
        const std::string_view data(buffer.data(), static_cast<size_t>(size));
        if (protocol) capture.stdout_data(data);
        else capture.stderr_data(data);
        return true;
    }
    if (size < 0) {
        if (errno == EAGAIN || errno == EINTR) return false;
        native.native_failure("crash", "read", static_cast<unsigned>(errno));
    }
    pipe.reset();
    return false;
}

class SpawnSetup {
public:
    ~SpawnSetup() {
        if (has_actions) posix_spawn_file_actions_destroy(&actions);
        if (has_attributes) posix_spawnattr_destroy(&attributes);
    }

    int initialize() {
        auto rc = posix_spawn_file_actions_init(&actions);
        if (rc != 0) return rc;
        has_actions = true;
        rc = posix_spawnattr_init(&attributes);
        if (rc != 0) return rc;
        has_attributes = true;
        // 起動時に独立したプロセスグループへ配置し、子孫も同じ期限で終了させる。
        rc = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
        return rc == 0 ? posix_spawnattr_setpgroup(&attributes, 0) : rc;
    }

    posix_spawn_file_actions_t actions{};
    posix_spawnattr_t attributes{};
private:
    bool has_actions = false;
    bool has_attributes = false;
};

void reap_later(pid_t child) {
    // 終了が遅い子は診断を先へ進め、終了した時点で待機状態を回収する。
    try {
        std::thread([child] {
            while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
        }).detach();
    } catch (const std::system_error&) {
        // スレッドを確保できない場合も、呼び出し元の待ち時間の上限を維持する。
    }
}

NativeResult run_native(const std::filesystem::path& executable, const std::vector<std::string>& args,
    std::string_view input, Clock::time_point deadline, Capture& capture) {
    NativeResult result;
    Descriptor in, out, err, childIn, childOut, childErr;
    if (!make_pipe(in, childIn, false) || !make_pipe(out, childOut, true) || !make_pipe(err, childErr, true)) {
        result.native_failure("spawn_failed", "pipe2/socketpair", static_cast<unsigned>(errno));
        return result;
    }
    SpawnSetup setup;
    auto rc = setup.initialize();
    if (rc != 0) {
        result.native_failure("spawn_failed", "posix_spawnattr", static_cast<unsigned>(rc));
        return result;
    }
    const int endpoints[] = {childIn.get(), childOut.get(), childErr.get()};
    for (int fd = 0; fd <= STDERR_FILENO; ++fd) {
        rc = posix_spawn_file_actions_adddup2(&setup.actions, endpoints[fd], fd);
        if (rc != 0) {
            result.native_failure("spawn_failed", "posix_spawn_file_actions_adddup2", static_cast<unsigned>(rc));
            return result;
        }
    }
    auto executableName = executable.native();
    std::vector<char*> argv{executableName.data()};
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    pid_t child = -1;
    rc = posix_spawn(&child, executable.c_str(), &setup.actions, &setup.attributes, argv.data(), environ);
    if (rc != 0) {
        result.native_failure("spawn_failed", "posix_spawn", static_cast<unsigned>(rc));
        return result;
    }
    childIn.reset();
    childOut.reset();
    childErr.reset();

    bool stopping = false;
    bool reaped = false;
    for (;;) {
        if (!reaped) {
            siginfo_t info{};
            if (waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOHANG | WNOWAIT) < 0) {
                if (errno == ECHILD) reaped = true;
                if (errno != EINTR) result.native_failure("crash", "waitid", static_cast<unsigned>(errno));
            } else if (info.si_pid == child) {
                // グループの先頭プロセスを回収する前に子孫を終了させ、番号の再利用と競合しないようにする。
                if (!stopping) kill(-child, SIGKILL);
                if (waitpid(child, nullptr, WNOHANG) == child) {
                    reaped = true;
                    if (info.si_code == CLD_EXITED) result.exit_code = info.si_status;
                    else result.signal = info.si_status;
                }
            }
        }

        const auto now = Clock::now();
        if (!stopping && (reaped || capture.error || result.reason || now >= deadline)) {
            if (!reaped) kill(-child, SIGKILL);
            if (!reaped && !capture.error && !result.reason) result.reason = "timeout";
            in.reset();
            deadline = now + exit_grace;
            stopping = true;
        }
        if (stopping && (now >= deadline || (reaped && !out && !err))) break;

        drain_pipe(out, capture, true, result);
        drain_pipe(err, capture, false, result);
        if (in && !input.empty()) {
            const auto written = send(in.get(), input.data(), std::min(input.size(), size_t{8192}), MSG_NOSIGNAL);
            if (written > 0) input.remove_prefix(static_cast<size_t>(written));
            else if (written < 0 && errno != EAGAIN && errno != EINTR) in.reset();
        }
        if (input.empty()) in.reset();
        pollfd ready[] = {{out.get(), POLLIN, 0}, {err.get(), POLLIN, 0}, {in.get(), POLLOUT, 0}};
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (poll(ready, 3, static_cast<int>(std::clamp(left, 0ms, poll_interval).count())) < 0 && errno != EINTR) {
            result.native_failure("crash", "poll", static_cast<unsigned>(errno));
        }
    }
    if (!reaped) reap_later(child);
    return result;
}
#endif

ProbeResult run_probe_impl(const std::filesystem::path& executable, const std::vector<std::string>& args,
    std::string_view input, std::chrono::milliseconds timeout, std::string_view expectedType) {
    Capture capture(expectedType);
    const auto validArgument = [](const std::string& value) { return value.find('\0') == std::string::npos; };
    if (!executable.is_absolute() || executable.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos
        || !std::all_of(args.begin(), args.end(), validArgument)) {
        return {{}, failure_json("spawn_failed", "Invalid child path or arguments", capture)};
    }
    std::error_code error;
    const auto status = std::filesystem::status(executable, error);
    if (status.type() == std::filesystem::file_type::not_found) {
        return {{}, failure_json("probe_missing", "Probe executable was not found in the probe directory", capture)};
    }
    if (error || !std::filesystem::is_regular_file(status)) {
        NativeResult native;
        if (error) native.native_failure("spawn_failed", "filesystem::status", static_cast<unsigned>(error.value()));
        return {{}, failure_json("spawn_failed", "Could not check the probe executable", capture, native)};
    }
    if (expectedType != "inventory" && expectedType != "devices" && expectedType != "result") {
        return {{}, failure_json("protocol_error", "Invalid requested response type", capture)};
    }
    const auto now = Clock::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    const auto native = run_native(executable, args, input, now + std::clamp(timeout, 0ms, maximum), capture);
    if (native.reason && (std::string_view(native.reason) == "timeout" || std::string_view(native.reason) == "spawn_failed")) {
        const auto message = std::string_view(native.reason) == "timeout"
            ? "Child did not exit before the timeout" : "Could not start the child";
        return {{}, failure_json(native.reason, message, capture, native)};
    }
    if (capture.error) return {{}, failure_json("protocol_error", capture.error, capture, native)};
    if (native.reason) return {{}, failure_json(native.reason, "Could not communicate with or wait for the child", capture, native)};
    if (!capture.terminal.is_null() && !capture.incomplete_line()) return {std::move(capture.terminal), {}};

#ifdef __linux__
    if (auto failure = linux_loader_failure(capture, native); !failure.is_null()) return {{}, std::move(failure)};
#endif
    const bool crashed = !native.signal.is_null() || (!native.exit_code.is_null() && native.exit_code != 0);
    return {{}, failure_json(crashed ? "crash" : "protocol_error", "Child did not return a complete final response", capture, native)};
}

} // namespace

ProbeResult run_probe(const std::filesystem::path& executable, const std::vector<std::string>& args,
    std::string_view input, std::chrono::milliseconds timeout, std::string_view expectedType) {
    // タイムアウト時の回収や起動失敗も、親が待った時間として含める。
    const auto start = Clock::now();
    auto result = run_probe_impl(executable, args, input, timeout, expectedType);
    result.elapsed_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return result;
}

std::filesystem::path executable_directory() {
#ifdef _WIN32
    for (tstring path(256, _T('\0')); path.size() <= 32768; path.resize(path.size() * 2)) {
        const auto size = GetModuleFileName(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (size == 0) break;
        if (size < path.size()) return std::filesystem::path(path.substr(0, size)).parent_path();
    }
#else
    for (tstring path(256, _T('\0')); path.size() <= 32768; path.resize(path.size() * 2)) {
        const auto size = readlink("/proc/self/exe", path.data(), path.size());
        if (size < 0) break;
        if (static_cast<size_t>(size) < path.size()) {
            return std::filesystem::path(path.substr(0, static_cast<size_t>(size))).parent_path();
        }
    }
#endif
    return {};
}
