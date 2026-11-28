#include "encoder_test.h"
#include "inventory.h"
#include "build_version.h"
#include "probe_process.h"
#include "text_encoding.h"

#include <charconv>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using nlohmann::json;
namespace fs = std::filesystem;
using tostream = std::basic_ostream<TCHAR>;
using tostringstream = std::basic_ostringstream<TCHAR>;

bool write_text(FILE* stream, tstring_view text) {
    // Windowsのコンソールのコードページとリダイレクト先は、どちらもUTF-8に揃える。
    const auto bytes = to_utf8(text);
    return std::fwrite(bytes.data(), 1, bytes.size(), stream) == bytes.size();
}

struct Options {
    bool json_output = false;
    bool inventory_only = false;
    bool encode_test = false;
    bool help = false;
    bool version = false;
    fs::path probe_dir;
    std::chrono::milliseconds timeout = std::chrono::seconds(30);
#ifndef _WIN32
    fs::path sysfs = "/sys";
    fs::path dev = "/dev";
#endif
};

bool parse(int argc, TCHAR** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const tstring_view arg(argv[i]);
        if (arg == _T("--json")) {
            options.json_output = true;
        } else if (arg == _T("--inventory-only")) {
            options.inventory_only = true;
        } else if (arg == _T("--encode-test")) {
            options.encode_test = true;
        } else if (arg == _T("--version")) {
            options.version = true;
        } else if (arg == _T("--help") || arg == _T("-h")) {
            options.help = true;
        } else if (arg == _T("--probe-dir") && i + 1 < argc && argv[i + 1][0] != _T('\0')) {
            options.probe_dir = fs::path(argv[++i]);
        } else if (arg == _T("--timeout") && i + 1 < argc) {
            const auto value = to_utf8(argv[++i]);
            int seconds = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), seconds);
            if (result.ec != std::errc() || result.ptr != value.data() + value.size() || seconds < 1 || seconds > 3600) {
                write_text(stderr, _T("--timeout requires a value between 1 and 3600 seconds.\n"));
                return false;
            }
            options.timeout = std::chrono::seconds(seconds);
#ifndef _WIN32
        } else if ((arg == _T("--sysfs-root") || arg == _T("--dev-root")) && i + 1 < argc && argv[i + 1][0] != _T('\0')) {
            (arg == _T("--sysfs-root") ? options.sysfs : options.dev) = fs::path(argv[++i]).lexically_normal();
#endif
        } else {
            write_text(stderr, _T("Invalid argument: ") + tstring(arg) + _T('\n'));
            return false;
        }
    }
    return true;
}

tstring capacity(const json& value) {
    const auto bytes = value.get<uint64_t>();
    constexpr uint64_t mib = 1024 * 1024;
    constexpr uint64_t gib = mib * 1024;
    const auto unit = bytes >= gib ? gib : mib;
    tostringstream out;
    out << std::fixed << std::setprecision(1) << static_cast<double>(bytes) / unit << (unit == gib ? _T(" GiB") : _T(" MiB"));
    return out.str();
}

tstring describe_vram(const json& vram) {
    const auto kind = vram.at("kind");
    const auto value = [&]() -> tstring {
        if (kind == "uma") {
            const auto& reserved = vram.at("reserved_bytes");
            return reserved.is_null() ? _T("shared (UMA)") : _T("shared (UMA, reserved ") + capacity(reserved) + _T(")");
        }
        const auto& dedicated = vram.at("dedicated_bytes");
        if (!dedicated.is_null()) return capacity(dedicated);
        const auto reported = vram.value("reported_dedicated_bytes", json(nullptr));
        if (!reported.is_null()) return _T("unknown type, driver reported ") + capacity(reported);
        const auto device = vram.value("reported_device_bytes", json(nullptr));
        return device.is_null() ? _T("unknown") : _T("unknown type, device total ") + capacity(device);
    }();
    const auto source = vram.value("source", json(nullptr));
    auto description = source.is_string() ? value + _T(" (") + from_utf8(source.get_ref<const std::string&>()) + _T(")") : value;
    const auto& used = vram.at("used_bytes");
    description += used.is_null() ? _T(", used unknown") : _T(", used ") + capacity(used);
    return description;
}

const TCHAR* status_label(std::string_view status) {
    if (status == "available") return _T("OK");
    if (status == "partial") return _T("partial");
    if (status == "unverified") return _T("unverified");
    if (status == "not_applicable") return _T("n/a");
    if (status == "not_tested") return _T("not tested");
    return _T("failed");
}

tstring reason_label(std::string_view reason) {
    static constexpr std::pair<std::string_view, tstring_view> labels[] = {
        {"available", _T("available")}, {"partial", _T("partial")}, {"failed", _T("failed")}, {"unverified", _T("unverified")},
        {"encoded", _T("encoded")}, {"supported", _T("supported")}, {"not_applicable", _T("n/a")}, {"not_tested", _T("not tested")},
        {"unsupported_codec", _T("unsupported")}, {"backend_not_built", _T("backend not built")},
        {"library_missing", _T("library missing")}, {"library_load_failed", _T("library load failed")},
        {"symbol_missing", _T("symbol missing")}, {"driver_api_mismatch", _T("driver API mismatch")},
        {"permission_denied", _T("permission denied")}, {"device_not_visible", _T("GPU not visible")},
        {"device_mismatch", _T("GPU mismatch")}, {"identity_unavailable", _T("GPU identity unavailable")},
        {"session_open_failed", _T("session open failed")}, {"encoder_init_failed", _T("encoder init failed")},
        {"encode_failed", _T("encode failed")}, {"no_output", _T("no output")},
        {"probe_missing", _T("probe missing")}, {"spawn_failed", _T("probe start failed")},
        {"timeout", _T("timeout")}, {"crash", _T("crash")}, {"protocol_error", _T("protocol error")},
        {"inventory_scope_limited", _T("inventory scope limited")}, {"vram_unavailable", _T("VRAM unavailable")},
        {"enumeration_failed", _T("GPU enumeration failed")}, {"test_failed", _T("encoder test failed")}
    };
    for (const auto& [code, label] : labels) {
        if (reason == code) return tstring(label);
    }
    return from_utf8(reason);
}

tstring describe_failure(std::string_view reason, const json& failure) {
    auto text = reason_label(reason);
    if (!failure.is_object()) return text;

    const auto str = [&](const char* key) {
        const auto it = failure.find(key);
        return it != failure.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    auto detail = str("module");
    const auto symbol = str("symbol");
    if (!symbol.empty()) {
        if (!detail.empty()) detail += "!";
        detail += symbol;
    }
    const auto message = str("message");
    const auto required_by = message.find(" (required by ");
    if (reason == "library_load_failed" && !detail.empty() && required_by != std::string::npos
        && message.rfind(detail + " lacks ", 0) == 0) {
        text = _T("library version too old");
        detail = message.substr(0, required_by);
    }
    if (detail.empty()) detail = message;
    if (!detail.empty()) {
        for (char& c : detail) {
            if (c == '\r' || c == '\n') c = ' ';
        }
        const auto last = detail.find_last_not_of(" \t");
        detail = last == std::string::npos ? std::string() : detail.substr(0, last + 1);
        // 補足の文末だけ整え、モジュールやシンボルの名前は保持する。
        if (detail.empty()) return text;
        if (str("module").empty() && symbol.empty() && detail.back() == '.') detail.pop_back();
        if (!detail.empty()) text += _T(" (") + from_utf8(detail) + _T(")");
    }
    return text;
}

void print_codec_results(tostream& out, const json& backend, tstring_view continuation, const json* automatic = nullptr) {
    static constexpr const char* codecs[][2] = {{"h264", "H.264"}, {"hevc", "HEVC"}, {"av1", "AV1"}};
    const auto codes = backend.find("codecs");
    const auto details = backend.find("details");
    const auto shared_backend = [&]() -> std::string_view {
        if (!automatic) return {};
        std::string_view shared;
        for (const auto& codec : codecs) {
            const auto used = automatic->find(codec[0]);
            if (used == automatic->end() || !used->is_string()) return {};
            const auto& value = used->get_ref<const std::string&>();
            if (value.empty() || (!shared.empty() && shared != value)) return {};
            shared = value;
        }
        return shared;
    }();
    bool printed_success = false;
    std::vector<tstring> failures;
    if (codes != backend.end()) {
        for (const auto& codec : codecs) {
            const auto status = codes->find(codec[0]);
            if (status == codes->end() || !status->is_string()) continue;
            const auto& code = status->get_ref<const std::string&>();
            const json detail = details != backend.end() ? details->value(codec[0], json::object()) : json::object();
            tstring label = from_utf8(codec[1]);
            const bool success = code == "encoded" || code == "supported";
            if (!success) {
                label += _T(" ") + describe_failure(code, detail.value("failure", json(nullptr)));
            }
            if (automatic && shared_backend.empty()) {
                const auto used = automatic->find(codec[0]);
                if (used != automatic->end() && used->is_string()) {
                    label += _T(" (auto -> ") + from_utf8(used->get_ref<const std::string&>()) + _T(")");
                }
            }
            const auto warnings = detail.find("warnings");
            if (warnings != detail.end() && !warnings->empty()) {
                label += _T(" (warnings)");
            }
            if (success) {
                out << (printed_success ? _T(" / ") : _T("  ")) << label;
                printed_success = true;
            } else {
                failures.push_back(std::move(label));
            }
        }
    }
    if (!printed_success && failures.empty()) {
        const auto failure = backend.find("failure");
        if (failure != backend.end() && failure->is_object()) {
            const auto reason = failure->value("reason", std::string());
            if (!reason.empty()) out << _T("  ") << describe_failure(reason, *failure);
        }
    }
    if (!shared_backend.empty()) out << (printed_success ? _T(" ") : _T("  ")) << _T("(auto -> ") << from_utf8(shared_backend) << _T(")");
    out << _T('\n');
    for (const auto& line : failures) {
        out << continuation << line << _T('\n');
    }
}

void print_encoders(tostream& out, const json& encoders) {
    static constexpr const char* names[][2] = {{"nvenc", "NVEnc"}, {"qsvenc", "QSVEnc"}, {"vceenc", "VCEEnc"}};
    for (const auto& name : names) {
        const auto& encoder = encoders.at(name[0]);
        out << _T("       ") << std::left << std::setw(8) << from_utf8(name[1]) << status_label(encoder.at("status").get<std::string>());
        const auto backends = encoder.find("backends");
        const auto automatic = encoder.find("auto_result");
        if (automatic != encoder.end() && automatic->is_object()) {
            const auto selection = encoder.find("auto");
            print_codec_results(out, *automatic, _T("                 "), selection != encoder.end() ? &*selection : nullptr);
        } else if (backends != encoder.end() && backends->size() == 1) {
            print_codec_results(out, backends->begin().value(), _T("                 "));
            continue;
        } else {
            out << _T('\n');
        }
        if (backends != encoder.end()) {
            for (auto it = backends->begin(); it != backends->end(); ++it) {
                out << _T("               ") << std::left << std::setw(8) << from_utf8(it.key())
                    << status_label(it.value().at("status").get<std::string>());
                print_codec_results(out, it.value(), _T("                         "));
            }
        }
    }
}

int run(int argc, TCHAR** argv) {
    using Clock = std::chrono::steady_clock;
    const auto elapsed_since = [](Clock::time_point start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    };
    const auto start = Clock::now();
    Options options;
    if (!parse(argc, argv, options)) return 2;
    if (options.help) {
        write_text(stdout, _T("Usage: gpu_encoder_info [--inventory-only] [--json] [--encode-test] [--timeout SECONDS] [--version]\n"));
        return 0;
    }

    if (options.version) {
        write_text(stdout, from_utf8("gpu_encoder_info " GPU_ENCODER_INFO_VERSION " (" GPU_ENCODER_INFO_GIT_SHA ")\n"));
        return 0;
    }

    std::error_code path_error;
    const auto probe_dir = options.probe_dir.empty() ? executable_directory()
        : fs::absolute(options.probe_dir, path_error).lexically_normal();
    if (path_error) {
        write_text(stderr, _T("Could not resolve the probe directory.\n"));
        return 2;
    }

    auto gpus = json::array();
    auto diagnostics = json::array();
    auto inventory_probes = json::object();
    auto probe_devices = json::object();
    const auto inventory_start = Clock::now();
    std::string status = "complete";
    try {
#ifdef _WIN32
        inventory_windows(gpus, diagnostics, status);
#else
        inventory_linux(gpus, diagnostics, inventory_probes, status, options.sysfs, options.dev, probe_dir, options.timeout);
#endif
    } catch (const std::exception& error) {
        status = gpus.empty() ? "failed" : "partial";
        diagnostics.push_back({{"source", "inventory"}, {"reason", "enumeration_failed"},
            {"message", "Could not enumerate GPUs"}, {"details", {{"error", error.what()}}}});
    }
    for (size_t i = 0; i < gpus.size(); ++i) {
        auto& g = gpus[i];
        g["id"] = "gpu" + std::to_string(i);
        const auto& vendor = g.at("vendor");
        g["encoders"] = {
            {"nvenc", {{"status", vendor == "nvidia" ? "not_tested" : "not_applicable"}}},
            {"qsvenc", {{"status", vendor == "intel" ? "not_tested" : "not_applicable"}}},
            {"vceenc", {{"status", vendor == "amd" ? "not_tested" : "not_applicable"}}}
        };
    }
    const auto inventory_elapsed_ms = elapsed_since(inventory_start);
    double test_elapsed_ms = 0;
    bool test_error = false;
    if (!options.inventory_only && status != "failed" && !gpus.empty()) {
        const auto test_start = Clock::now();
        try {
            test_encoders(gpus, probe_devices, probe_dir, options.timeout, options.encode_test);
        } catch (const std::exception& error) {
            test_error = true;
            diagnostics.push_back({{"source", "encoder_test"}, {"reason", "test_failed"},
                {"message", "Could not complete the encoder tests"}, {"details", {{"error", error.what()}}}});
        }
        test_elapsed_ms = elapsed_since(test_start);
    }
    bool written = true;
    if (options.json_output) {
        const json report = {{"schema_version", 1}, {"inventory_status", status},
            {"elapsed_ms", elapsed_since(start)}, {"inventory_elapsed_ms", inventory_elapsed_ms}, {"test_elapsed_ms", test_elapsed_ms},
            {"inventory_probes", std::move(inventory_probes)}, {"probe_devices", std::move(probe_devices)},
            {"gpus", std::move(gpus)}, {"diagnostics", std::move(diagnostics)}};
        std::cout << report.dump(2, ' ', false, json::error_handler_t::replace) << '\n';
    } else {
        tostringstream out, errors;
        if (gpus.empty() && status != "failed") {
            out << _T("No supported GPUs found.\n");
        }
        for (const auto& g : gpus) {
            out << _T('[') << from_utf8(g.at("id").get_ref<const std::string&>()) << _T("] ")
                << from_utf8(g.at("name").get_ref<const std::string&>()) << _T("   VRAM ") << describe_vram(g.at("vram")) << _T('\n');
            if (!options.inventory_only) print_encoders(out, g.at("encoders"));
        }
        for (const auto& d : diagnostics) {
            const auto& reason = d.at("reason").get_ref<const std::string&>();
            if (reason == "adapter_excluded") continue;
            errors << describe_failure(reason, d) << _T('\n');
        }
        written = write_text(stdout, out.str());
        written = std::fflush(stdout) == 0 && written;
        write_text(stderr, errors.str());
    }
    return status == "failed" || test_error || !written || !std::cout.flush() ? 1 : 0;
}
}

int _tmain(int argc, TCHAR** argv) {
#ifdef _WIN32
    const auto originalCodePage = GetConsoleOutputCP();
    if (originalCodePage) SetConsoleOutputCP(CP_UTF8);
#endif
    const auto result = run(argc, argv);
#ifdef _WIN32
    if (originalCodePage) SetConsoleOutputCP(originalCodePage);
#endif
    return result;
}
