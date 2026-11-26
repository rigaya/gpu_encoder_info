#include "encoder_test.h"
#include "inventory.h"
#include "build_version.h"
#include "probe_process.h"

#include <charconv>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {
using nlohmann::json;
namespace fs = std::filesystem;

struct Options {
    bool json_output = false;
    bool inventory_only = false;
    bool help = false;
    bool version = false;
    fs::path probe_dir;
    std::chrono::milliseconds timeout = std::chrono::seconds(30);
#ifndef _WIN32
    fs::path sysfs = "/sys";
    fs::path dev = "/dev";
#endif
};

bool parse(const std::vector<std::string>& args, Options& options) {
    for (size_t i = 1; i < args.size(); ++i) {
        const auto& arg = args[i];
        if (arg == "--json") {
            options.json_output = true;
        } else if (arg == "--inventory-only") {
            options.inventory_only = true;
        } else if (arg == "--version") {
            options.version = true;
        } else if (arg == "--help" || arg == "-h") {
            options.help = true;
        } else if (arg == "--probe-dir" && i + 1 < args.size() && !args[i + 1].empty()) {
            options.probe_dir = fs::u8path(args[++i]);
        } else if (arg == "--timeout" && i + 1 < args.size()) {
            const auto& value = args[++i];
            int seconds = 0;
            const auto result = std::from_chars(value.data(), value.data() + value.size(), seconds);
            if (result.ec != std::errc() || result.ptr != value.data() + value.size() || seconds < 1 || seconds > 3600) {
                std::cerr << "--timeoutには1から3600までの秒数を指定してください。\n";
                return false;
            }
            options.timeout = std::chrono::seconds(seconds);
#ifndef _WIN32
        } else if ((arg == "--sysfs-root" || arg == "--dev-root") && i + 1 < args.size() && !args[i + 1].empty()) {
            (arg == "--sysfs-root" ? options.sysfs : options.dev) = fs::path(args[++i]).lexically_normal();
#endif
        } else {
            std::cerr << "無効な引数です " << arg << '\n';
            return false;
        }
    }
    return true;
}

std::string capacity(const json& value) {
    const auto bytes = value.get<uint64_t>();
    constexpr uint64_t mib = 1024 * 1024;
    constexpr uint64_t gib = mib * 1024;
    const auto unit = bytes >= gib ? gib : mib;
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << static_cast<double>(bytes) / unit << (unit == gib ? " GiB" : " MiB");
    return out.str();
}

std::string describe_vram(const json& vram) {
    const auto kind = vram.at("kind");
    const auto value = [&]() -> std::string {
        if (kind == "uma") {
            const auto& reserved = vram.at("reserved_bytes");
            return reserved.is_null() ? "共有 (UMA)" : "共有 (UMA、予約 " + capacity(reserved) + ")";
        }
        const auto& dedicated = vram.at("dedicated_bytes");
        if (!dedicated.is_null()) return capacity(dedicated);
        const auto reported = vram.value("reported_dedicated_bytes", json(nullptr));
        if (!reported.is_null()) return "種別不明、ドライバー報告 " + capacity(reported);
        const auto device = vram.value("reported_device_bytes", json(nullptr));
        return device.is_null() ? "不明" : "種別不明、デバイス総量 " + capacity(device);
    }();
    const auto source = vram.value("source", json(nullptr));
    return source.is_string() ? value + " (" + source.get<std::string>() + ")" : value;
}

const char *status_label(const std::string& status) {
    if (status == "available") return "OK";
    if (status == "partial") return "部分成功";
    if (status == "unverified") return "未照合";
    if (status == "not_applicable") return "対象外";
    if (status == "not_tested") return "未試験";
    return "失敗";
}

std::string_view reason_label(std::string_view reason) {
    static constexpr const char* labels[][2] = {
        {"available", "利用可能"}, {"partial", "部分成功"}, {"failed", "失敗"}, {"unverified", "未照合"},
        {"encoded", "符号化成功"}, {"not_applicable", "対象外"}, {"not_tested", "未試験"},
        {"unsupported_codec", "非対応"}, {"backend_not_built", "バックエンド未搭載"},
        {"library_missing", "ライブラリなし"}, {"library_load_failed", "ライブラリ読み込み失敗"},
        {"symbol_missing", "シンボルなし"}, {"driver_api_mismatch", "ドライバーAPI不一致"},
        {"permission_denied", "権限不足"}, {"device_not_visible", "GPU検出不可"},
        {"device_mismatch", "GPU不一致"}, {"identity_unavailable", "GPU識別子なし"},
        {"session_open_failed", "セッション開始失敗"}, {"encoder_init_failed", "エンコーダー初期化失敗"},
        {"encode_failed", "符号化失敗"}, {"no_output", "出力なし"},
        {"probe_missing", "診断子なし"}, {"spawn_failed", "診断子の起動失敗"},
        {"timeout", "タイムアウト"}, {"crash", "異常終了"}, {"protocol_error", "通信形式エラー"}
    };
    for (const auto& label : labels) {
        if (reason == label[0]) return label[1];
    }
    return reason;
}

std::string describe_failure(std::string_view reason, const json& failure) {
    std::string text(reason_label(reason));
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
        && message.rfind(detail + " に ", 0) == 0) {
        text = "ライブラリの版が古い";
        detail = message.substr(0, required_by);
    }
    if (detail.empty()) detail = message;
    if (!detail.empty()) {
        for (char& c : detail) {
            if (c == '\r' || c == '\n') c = ' ';
        }
        const auto last = detail.find_last_not_of(" \t");
        detail = last == std::string::npos ? std::string() : detail.substr(0, last + 1);
        constexpr std::string_view period = "。";
        if (detail.size() >= period.size() && detail.compare(detail.size() - period.size(), period.size(), period) == 0) {
            detail.resize(detail.size() - period.size());
        }
        if (!detail.empty()) text += " (" + detail + ")";
    }
    return text;
}

void print_codec_results(const json& backend, std::string_view continuation, const json* automatic = nullptr) {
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
    std::vector<std::string> failures;
    if (codes != backend.end()) {
        for (const auto& codec : codecs) {
            const auto status = codes->find(codec[0]);
            if (status == codes->end() || !status->is_string()) continue;
            const auto& code = status->get_ref<const std::string&>();
            const json detail = details != backend.end() ? details->value(codec[0], json::object()) : json::object();
            std::string label(codec[1]);
            if (code != "encoded") {
                label += " " + describe_failure(code, detail.value("failure", json(nullptr)));
            }
            if (automatic && shared_backend.empty()) {
                const auto used = automatic->find(codec[0]);
                if (used != automatic->end() && used->is_string()) {
                    label += " (auto → " + used->get_ref<const std::string&>() + ")";
                }
            }
            const auto warnings = detail.find("warnings");
            if (warnings != detail.end() && !warnings->empty()) {
                label += " (警告あり)";
            }
            if (code == "encoded") {
                std::cout << (printed_success ? " / " : "  ") << label;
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
            if (!reason.empty()) std::cout << "  " << describe_failure(reason, *failure);
        }
    }
    if (!shared_backend.empty()) std::cout << (printed_success ? " " : "  ") << "(auto → " << shared_backend << ")";
    std::cout << '\n';
    for (const auto& line : failures) {
        std::cout << continuation << line << '\n';
    }
}

void print_encoders(const json& encoders) {
    static constexpr const char* names[][2] = {{"nvenc", "NVEnc"}, {"qsvenc", "QSVEnc"}, {"vceenc", "VCEEnc"}};
    for (const auto& name : names) {
        const auto& encoder = encoders.at(name[0]);
        std::cout << "       " << std::left << std::setw(8) << name[1] << status_label(encoder.at("status").get<std::string>());
        const auto backends = encoder.find("backends");
        const auto automatic = encoder.find("auto_result");
        if (automatic != encoder.end() && automatic->is_object()) {
            const auto selection = encoder.find("auto");
            print_codec_results(*automatic, "                 ", selection != encoder.end() ? &*selection : nullptr);
        } else if (backends != encoder.end() && backends->size() == 1) {
            print_codec_results(backends->begin().value(), "                 ");
            continue;
        } else {
            std::cout << '\n';
        }
        if (backends != encoder.end()) {
            for (auto it = backends->begin(); it != backends->end(); ++it) {
                std::cout << "               " << std::left << std::setw(8) << it.key()
                    << status_label(it.value().at("status").get<std::string>());
                print_codec_results(it.value(), "                         ");
            }
        }
    }
}

int run(const std::vector<std::string>& args) {
    Options options;
    if (!parse(args, options)) return 2;
    if (options.help) {
        std::cout << "Usage: gpu_encoder_info [--inventory-only] [--json] [--timeout SECONDS] [--version]\n";
        return 0;
    }

    if (options.version) {
        std::cout << "gpu_encoder_info " GPU_ENCODER_INFO_VERSION " (" GPU_ENCODER_INFO_GIT_SHA ")\n";
        return 0;
    }

    std::error_code path_error;
    const auto probe_dir = options.probe_dir.empty() ? executable_directory()
        : fs::absolute(options.probe_dir, path_error).lexically_normal();
    if (path_error) {
        std::cerr << "診断用実行ファイルのディレクトリを解決できませんでした。\n";
        return 2;
    }

    auto gpus = json::array();
    auto diagnostics = json::array();
    std::string status = "complete";
    try {
#ifdef _WIN32
        inventory_windows(gpus, diagnostics, status);
#else
        inventory_linux(gpus, diagnostics, status, options.sysfs, options.dev, probe_dir, options.timeout);
#endif
    } catch (const std::exception& error) {
        status = gpus.empty() ? "failed" : "partial";
        diagnostics.push_back({{"source", "inventory"}, {"reason", "enumeration_failed"}, {"message", error.what()}});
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
    bool test_error = false;
    if (!options.inventory_only && status != "failed") {
        try {
            test_encoders(gpus, probe_dir, options.timeout);
        } catch (const std::exception& error) {
            test_error = true;
            diagnostics.push_back({{"source", "encoder_test"}, {"reason", "test_failed"}, {"message", error.what()}});
        }
    }
    if (options.json_output) {
        const json report = {{"schema_version", 1}, {"inventory_status", status},
            {"gpus", std::move(gpus)}, {"diagnostics", std::move(diagnostics)}};
        std::cout << report.dump(2, ' ', false, json::error_handler_t::replace) << '\n';
    } else {
        if (gpus.empty() && status != "failed") {
            std::cout << "対象GPUを検出できませんでした。\n";
        }
        for (const auto& g : gpus) {
            std::cout << '[' << g.at("id").get_ref<const std::string&>() << "] "
                << g.at("name").get_ref<const std::string&>() << "   VRAM " << describe_vram(g.at("vram")) << '\n';
            if (!options.inventory_only) print_encoders(g.at("encoders"));
        }
        for (const auto& d : diagnostics) {
            const auto& reason = d.at("reason").get_ref<const std::string&>();
            if (reason == "adapter_excluded") continue;
            std::cerr << describe_failure(reason, d) << '\n';
        }
    }
    return status == "failed" || test_error || !std::cout.flush() ? 1 : 0;
}

#ifdef _WIN32
std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), count, nullptr, nullptr);
    return result;
}
#endif
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) args.push_back(utf8(argv[i]));
    const auto originalCodePage = GetConsoleOutputCP();
    if (originalCodePage) SetConsoleOutputCP(CP_UTF8);
    const auto result = run(args);
    if (originalCodePage) SetConsoleOutputCP(originalCodePage);
    return result;
}
#else
int main(int argc, char** argv) {
    return run({argv, argv + argc});
}
#endif
