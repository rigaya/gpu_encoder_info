#include "../json/json.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {
using nlohmann::json;
namespace fs = std::filesystem;

constexpr size_t frame_size = 1280 * 720 * 3 / 2;
constexpr size_t frame_count = 4;

void send(json row) {
    row["protocol"] = 1;
    std::cout << row.dump() << std::endl;
}

std::string argument(const std::vector<std::string>& args, const std::string& key) {
    const auto it = std::find(args.begin(), args.end(), key);
    return it != args.end() && std::next(it) != args.end() ? *std::next(it) : std::string();
}

json failure(const std::string& reason) {
    return {
        {"stage", "encoder_init"}, {"reason", reason}, {"api", "FixtureInit"}, {"code", 42},
        {"message", "fixture failure"}, {"module", "fixture-driver.dll"}, {"symbol", nullptr}
    };
}

int device_index(const json& target, const std::string& backend) {
    return target.value("indices", json::object()).value(backend, target.at("index").get<int>());
}

json device(const json& target, int index) {
    return {
        {"encoder_device_index", index}, {"name", target.value("name", "probe GPU name")},
        {"pci_bdf", target.at("bdf")}, {"luid", target.at("luid")}, {"drm_render_node", nullptr}
    };
}

#ifdef _WIN32
int entry(int argc, wchar_t** argv) {
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _setmode(_fileno(stdin), _O_BINARY);
    const fs::path exe(argv[0]);
    const auto process = GetCurrentProcessId();
    // この偽の子の引数はすべてASCIIの固定値を使う。
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg(argv[i]);
        auto& value = args.emplace_back();
        for (const auto ch : arg) value.push_back(static_cast<char>(ch));
    }
#else
int entry(int argc, char** argv) {
    const rlimit no_core_dump{0, 0};
    setrlimit(RLIMIT_CORE, &no_core_dump);
    const fs::path exe(argv[0]);
    const auto process = getpid();
    const std::vector<std::string> args(argv + 1, argv + argc);
#endif
    const auto name = exe.stem().string();
    const auto parent = exe.parent_path();
    std::ifstream configure(parent / "fixture.json");
    const auto config = json::parse(configure);
    const auto& probe = config.at(name);
    const auto& targets = probe.at("targets");
    const auto mode = args.at(0);
    const auto requested = argument(args, "--backend");
    const auto backend = requested.empty() ? std::string("nvenc") : requested;
    const json build{{"encoder", name}, {"version", "test"}, {"rev", "fixture"}};
    auto record = [&](const std::string& event, json input = nullptr) {
        std::ofstream out(parent / "calls.jsonl", std::ios::app);
        out << json({
            {"event", event}, {"child", name}, {"args", args}, {"process", process}, {"input", std::move(input)}
        }).dump() << '\n';
        out.flush();
    };

    if (mode == "--probe-inventory") {
        record("inventory_start");
        auto rows = json::array();
        for (const auto& target : targets) {
            rows.push_back({
                {"cuda_index", target.at("index")}, {"pci_bdf", target.at("bdf")},
                {"name", "same GPU name"}, {"uuid", nullptr}, {"total_mem_bytes", 17}, {"integrated", false}
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        send({{"type", "inventory"}, {"build", build}, {"devices", rows}, {"failure", nullptr}});
        record("inventory_done");
        return 0;
    }
    if (mode == "--probe-devices") {
        record("devices");
        auto rows = json::array();
        for (const auto& target : targets) {
            if (!target.value("list", true)) continue;
            auto row = device(target, device_index(target, backend));
            row["encode"] = target.value("encode", json{{"h264", true}, {"hevc", true}, {"av1", false}});
            row["encode_failure"] = row["encode"].is_null() ? failure("session_open_failed") : json(nullptr);
            for (const auto* key : {"encode_test_visible", "cuda_compute_capability", "driver_version"}) {
                if (target.contains(key)) row[key] = target.at(key);
            }
            if (probe.value("identity_unavailable", false)) {
                row["pci_bdf"] = nullptr;
                row["luid"] = nullptr;
            } else if (probe.value("list_luid_only", false)) {
                row["pci_bdf"] = nullptr;
            }
            rows.push_back(std::move(row));
        }
        send({{"type", "devices"}, {"backend", backend}, {"build", build}, {"devices", rows}, {"failure", nullptr}});
        return 0;
    }
    if (mode != "--probe-report") return 2;

    const std::string input{std::istreambuf_iterator<char>(std::cin), {}};
    uint32_t fingerprint = 2166136261u;
    for (const unsigned char byte : input) fingerprint = (fingerprint ^ byte) * 16777619u;
    bool varied = input.size() == frame_size * frame_count;
    for (size_t i = 1; varied && i < frame_count; ++i) {
        varied = input.compare((i - 1) * frame_size, frame_size, input, i * frame_size, frame_size) != 0;
    }
    record("report", {{"bytes", input.size()}, {"varied", varied}, {"fingerprint", fingerprint}});
    if (!varied) return 2;
    const auto codec = argument(args, "-c");
    const auto index = std::stoi(argument(args, "-d"));
    auto target = std::find_if(targets.begin(), targets.end(), [&](const auto& candidate) {
        return device_index(candidate, backend) == index;
    });
    if (target == targets.end()) return 2;

    const auto used = backend == "auto" ? probe.at("auto_backend").get<std::string>() : backend;
    const auto actions = target->at("actions");
    const auto action = actions.value(backend, json::object()).value(codec, std::string("encoded"));
    send({{"type", "event"}, {"stage", "encode"}});
    if (action == "crash") std::abort();
    if (action == "timeout") {
        std::this_thread::sleep_for(std::chrono::seconds(8));
        return 2;
    }

    auto opened = device(*target, index);
    opened.erase("name");
    const bool encoded = action == "encoded" || action == "warning" || action == "mismatch" || action == "unknown";
    auto warnings = json::array();
    if (action == "warning") {
        warnings.push_back({{"api", "MFXVideoENCODE_Init"}, {"code", 4}, {"message", "MFX_WRN_PARTIAL_ACCELERATION"}});
    } else if (action == "mismatch") {
        // LUIDが一致しても、矛盾するPCIアドレスを成功とみなさないことを調べる。
        opened["pci_bdf"] = "0000:7f:1f.7";
    } else if (action == "unknown") {
        opened["pci_bdf"] = nullptr;
        opened["luid"] = nullptr;
    }
    send({
        {"type", "result"}, {"build", build}, {"codec", codec}, {"backend_requested", backend},
        {"backend_used", used}, {"device", opened}, {"status", encoded ? "encoded" : action},
        {"frames", encoded ? 4 : 0}, {"bytes", encoded ? 2500 : 0}, {"warnings", warnings},
        {"failure", encoded ? json(nullptr) : failure(action)}
    });
    return encoded ? 0 : 1;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        return entry(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
