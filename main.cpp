#include "inventory.h"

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
        } else if (arg == "--help" || arg == "-h") {
            options.help = true;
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

int run(const std::vector<std::string>& args) {
    Options options;
    if (!parse(args, options)) return 2;
    if (options.help) {
        std::cout << "Usage: gpu-encoder-info [--inventory-only] [--json] [--timeout SECONDS]\n";
        return 0;
    }

    auto gpus = json::array();
    auto diagnostics = json::array();
    std::string status = "complete";
    try {
#ifdef _WIN32
        inventory_windows(gpus, diagnostics, status);
#else
        inventory_linux(gpus, diagnostics, status, options.sysfs, options.dev, options.timeout);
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
    if (!options.inventory_only) {
        diagnostics.push_back({{"source", "cli"}, {"reason", "tests_not_implemented"},
            {"message", "エンコード試験は未実装のため、GPU一覧を表示します。"}});
    }
    if (options.json_output) {
        const json report = {{"schema_version", 1}, {"inventory_status", status},
            {"gpus", std::move(gpus)}, {"diagnostics", std::move(diagnostics)}};
        std::cout << report.dump(2, ' ', false, json::error_handler_t::replace) << '\n';
    } else {
        for (const auto& g : gpus) {
            std::cout << '[' << g.at("id").get_ref<const std::string&>() << "] "
                << g.at("name").get_ref<const std::string&>() << "   VRAM " << describe_vram(g.at("vram")) << '\n';
        }
        for (const auto& d : diagnostics) {
            std::cerr << d.at("reason").get_ref<const std::string&>();
            const auto detail = d.value("message", json(nullptr));
            if (detail.is_string()) std::cerr << "  " << detail.get_ref<const std::string&>();
            std::cerr << '\n';
        }
    }
    return status == "failed" || !std::cout.flush() ? 1 : 0;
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
