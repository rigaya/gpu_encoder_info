#include "encoder_test.h"
#include "probe_process.h"
#include "rgy_gpu_inventory.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr std::array<const char*, 3> codecs = {"h264", "hevc", "av1"};
constexpr int width = 1280;
constexpr int height = 720;
constexpr int frame_count = 4;
#ifdef _WIN32
constexpr const char* null_device = "NUL";
constexpr const char* executable_suffix = "-probe.exe";
#else
constexpr const char* null_device = "/dev/null";
constexpr const char* executable_suffix = "-probe";
#endif

struct Encoder {
    const char* vendor;
    const char* name;
    const char* executable;
    std::vector<const char*> backends;
};

const std::array<Encoder, 3> encoders = {{
    {"nvidia", "nvenc", "nvencc", {"nvenc"}},
#ifdef _WIN32
    {"intel", "qsvenc", "qsvencc", {"qsv"}},
    {"amd", "vceenc", "vceencc", {"amf"}}
#else
    {"intel", "qsvenc", "qsvencc", {"qsv", "vaapi"}},
    {"amd", "vceenc", "vceencc", {"amf", "vaapi"}}
#endif
}};

std::string nv12_input() {
    constexpr auto y_size = width * height;
    constexpr auto frame_size = y_size * 3 / 2;
    std::string input(frame_size * frame_count, static_cast<char>(128));
    for (int i = 0; i < frame_count; ++i) {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                input[i * frame_size + y * width + x] = static_cast<char>((x + y + i * 8) & 255);
            }
        }
    }
    return input;
}

std::string_view text_value(const Json& row, const char* key) {
    const auto it = row.find(key);
    return it != row.end() && it->is_string() ? it->get_ref<const std::string&>() : std::string_view{};
}

struct Identity {
    std::optional<std::string> bdf;
    std::optional<uint64_t> luid;
};

Identity identity(const Json& row) {
    Identity id;
    id.bdf = rgy_gpu_inventory::normalize_pci_bdf(text_value(row, "pci_bdf"));
#ifdef _WIN32
    const auto value = text_value(row, "luid");
    if (value.size() == 16) {
        uint64_t parsed = 0;
        const auto end = value.data() + value.size();
        const auto result = std::from_chars(value.data(), end, parsed, 16);
        if (result.ec == std::errc() && result.ptr == end) id.luid = parsed;
    }
#endif
    return id;
}

enum class Match { same, different, unknown };

Match compare(const Identity& expected, const Identity& observed) {
    const bool bdf = expected.bdf && observed.bdf;
    const bool luid = expected.luid && observed.luid;
    if ((bdf && expected.bdf != observed.bdf) || (luid && expected.luid != observed.luid)) {
        return Match::different;
    }
    return bdf || luid ? Match::same : Match::unknown;
}

Json failure(const char* reason, const char* message) {
    return {
        {"stage", nullptr}, {"reason", reason}, {"api", nullptr}, {"code", nullptr},
        {"message", message}, {"module", nullptr}, {"symbol", nullptr}
    };
}

struct Selection {
    Json index;
    Json error;
    std::string_view name{};
    const Json* device = nullptr;
};

Selection select_device(const ProbeResult& probe, const Identity& target,
                        const std::vector<Identity>& known, bool encode_test) {
    if (!probe.failure.is_null()) return {nullptr, probe.failure};
    const auto& listing = probe.terminal.at("devices");
    const auto visible = [&](const Json& row) {
        return !encode_test || row.value("encode_test_visible", Json(true)) != false;
    };
    const Json* matched = nullptr;
    bool unknown = !target.bdf && !target.luid;
    for (const auto& candidate : listing) {
        if (!visible(candidate)) continue;
        const auto id = identity(candidate);
        const auto match = compare(target, id);
        unknown |= match == Match::unknown;
        if (match != Match::same) continue;
        if (matched || std::count_if(known.begin(), known.end(), [&](const Identity& other) {
            return compare(other, id) == Match::same;
        }) != 1) {
            return {nullptr, failure("identity_unavailable", "Multiple GPUs match the same identity.")};
        }
        matched = &candidate;
    }
    if (!matched) {
        if (!probe.terminal.at("failure").is_null()) return {nullptr, probe.terminal.at("failure")};
        return unknown
            ? Selection{nullptr, failure("identity_unavailable", "Could not match the GPU identity.")}
            : Selection{nullptr, failure("device_not_visible", "The probe did not list the target GPU.")};
    }

    const auto& index = matched->at("encoder_device_index");
    if (index.get<uint64_t>() > static_cast<uint64_t>((std::numeric_limits<int>::max)()) ||
        std::count_if(listing.begin(), listing.end(), [&](const Json& row) {
            return visible(row) && row.at("encoder_device_index") == index;
        }) != 1) {
        return {nullptr, failure("identity_unavailable", "Could not find a unique probe device index.")};
    }
    return {index, nullptr, text_value(*matched, "name"), matched};
}

std::vector<std::string> report_args(const Encoder& encoder, const char* backend, const Json& index,
                                     const char* codec) {
    std::vector<std::string> args = {"--probe-report", "-d", std::to_string(index.get<int>())};
    if (std::string_view(encoder.name) != "nvenc") {
        args.insert(args.end(), {"--backend", backend});
    }
    args.insert(args.end(), {
        "-c", codec, "--raw", "--input-csp", "nv12", "--input-res", std::to_string(width) + "x" + std::to_string(height),
        "--fps", "30", "-i", "-", "-o", null_device, "--output-format", "raw"
    });
    return args;
}

struct Trial {
    std::string status;
    Json details = {
        {"target_verified", false}, {"failure", nullptr}, {"warnings", Json::array()},
        {"device", nullptr}, {"frames", 0}, {"bytes", 0}, {"build", nullptr},
        {"backend_requested", nullptr}, {"backend_used", nullptr}
    };
};

Trial observe(const ProbeResult& result, const Encoder& encoder, std::string_view backend,
              std::string_view codec, const Identity& target, const std::vector<Identity>& known) {
    Trial trial;
    trial.details["elapsed_ms"] = result.elapsed_ms;
    if (!result.failure.is_null()) {
        trial.status = result.failure.at("reason").get<std::string>();
        trial.details["failure"] = result.failure;
        return trial;
    }
    const auto& row = result.terminal;
    for (const auto* key : {"failure", "warnings", "device", "frames", "bytes", "build", "backend_requested", "backend_used"}) {
        trial.details[key] = row.at(key);
    }
    const auto observed = identity(row.at("device"));
    auto match = compare(target, observed);
    if (match == Match::same && std::count_if(known.begin(), known.end(), [&](const Identity& other) {
        return compare(other, observed) == Match::same;
    }) != 1) {
        match = Match::unknown;
    }
    trial.details["target_verified"] = match == Match::same;
    const auto observed_codec = text_value(row, "codec");
    const auto requested_backend = text_value(row, "backend_requested");
    const auto used_backend = text_value(row, "backend_used");
    const auto encoded = row.at("status") == "encoded";
    const auto expected_backend = backend == "auto"
        ? std::any_of(encoder.backends.begin(), encoder.backends.end(), [&](const char* candidate) { return used_backend == candidate; })
        : used_backend == backend;

    // 応答の経路が要求と食い違った場合は、出力があっても試験の成功とみなさない。
    if (match == Match::different) {
        trial.status = "device_mismatch";
        if (!row.at("failure").is_null()) trial.details["child_failure"] = row.at("failure");
        trial.details["failure"] = failure("device_mismatch", "The encode test opened a different GPU.");
    } else if ((!observed_codec.empty() && observed_codec != codec) ||
               (!requested_backend.empty() && requested_backend != backend) ||
               (!used_backend.empty() && !expected_backend) ||
               (encoded && (observed_codec != codec || requested_backend != backend || !expected_backend))) {
        trial.status = "protocol_error";
        if (!row.at("failure").is_null()) trial.details["child_failure"] = row.at("failure");
        trial.details["failure"] = failure("protocol_error", "The probe returned an unexpected codec or backend.");
    } else if (encoded && !row.at("failure").is_null()) {
        trial.status = "protocol_error";
        trial.details["child_failure"] = row.at("failure");
        trial.details["failure"] = failure("protocol_error", "The success response contains failure details.");
    } else if (encoded && (row.at("frames") == 0 || row.at("bytes") == 0)) {
        trial.status = "no_output";
        trial.details["failure"] = failure("no_output", "The encode test produced no video data.");
    } else if (encoded && match == Match::unknown) {
        trial.status = "unverified";
        trial.details["failure"] = failure("identity_unavailable", "Could not match the GPU opened by the encode test.");
    } else {
        trial.status = row.at("status").get<std::string>();
        if (!encoded && row.at("failure").is_null()) {
            trial.details["failure"] = failure(trial.status.c_str(), nullptr);
        }
    }
    return trial;
}

Json backend_result(const Selection& selection) {
    return {
        {"status", text_value(selection.error, "reason") == "identity_unavailable" ? "unverified" : "failed"},
        {"target_verified", false}, {"encoder_device_index", selection.index},
        {"codecs", Json::object()}, {"failure", selection.error}, {"details", Json::object()}
    };
}

Json query_backend(const Selection& selection) {
    auto result = backend_result(selection);
    if (!selection.device) return result;

    result["target_verified"] = true;
    const auto encode = selection.device->find("encode");
    const auto query_failure = selection.device->find("encode_failure");
    const auto reason = query_failure != selection.device->end() && query_failure->is_object()
        ? text_value(*query_failure, "reason") : std::string_view{};
    bool supported = false;
    for (const auto* codec : codecs) {
        Json availability;
        if (encode != selection.device->end() && encode->is_object()) {
            availability = encode->value(codec, Json());
        }
        Json error;
        if (availability.is_boolean()) {
            const bool available = availability.get<bool>();
            supported |= available;
            result["codecs"][codec] = available ? "supported" : "unsupported_codec";
        } else {
            error = reason.empty()
                ? failure("protocol_error", "The probe did not report this codec's capability.") : *query_failure;
            result["failure"] = error;
            result["codecs"][codec] = error.at("reason");
        }
        result["details"][codec] = {{"target_verified", true}, {"failure", std::move(error)}};
    }
    if (supported) {
        result["status"] = result.at("failure").is_null() ? "available" : "partial";
        result["failure"] = nullptr;
    }
    return result;
}

Json run_backend(const fs::path& path, const Encoder& encoder, const char* backend,
                 const Selection& selection, const Identity& target, const std::vector<Identity>& known,
                 std::string_view input, std::chrono::milliseconds timeout) {
    auto aggregate = backend_result(selection);
    if (selection.index.is_null()) return aggregate;

    bool verified = false;
    bool encoded = false;
    bool warning = false;
    Json unverified_failure;
    for (const auto* codec : codecs) {
        const auto result = run_probe(path, report_args(encoder, backend, selection.index, codec), input, timeout, "result");
        auto trial = observe(result, encoder, backend, codec, target, known);
        verified |= trial.details.at("target_verified").get<bool>();
        if (trial.status == "encoded") {
            encoded = true;
            warning |= !trial.details.at("warnings").empty();
        } else if (trial.status == "unverified") {
            unverified_failure = trial.details.at("failure");
        }
        if (aggregate.at("failure").is_null() && !trial.details.at("failure").is_null()) {
            aggregate["failure"] = trial.details.at("failure");
        }
        aggregate["codecs"][codec] = trial.status;
        aggregate["details"][codec] = std::move(trial.details);
    }
    aggregate["target_verified"] = verified;
    if (encoded) {
        aggregate["status"] = warning ? "partial" : "available";
        aggregate["failure"] = nullptr;
    } else if (!unverified_failure.is_null()) {
        aggregate["status"] = "unverified";
        aggregate["failure"] = std::move(unverified_failure);
    }
    return aggregate;
}

Selection auto_selection(const std::vector<Selection>& selections,
                         const std::vector<const ProbeResult*>& listings, const Identity& target) {
    const auto first = std::find_if(selections.begin(), selections.end(), [](const Selection& selection) {
        return !selection.index.is_null();
    });
    if (first == selections.end()) {
        const auto uncertain = std::find_if(selections.begin(), selections.end(), [](const Selection& selection) {
            return text_value(selection.error, "reason") == "identity_unavailable";
        });
        return uncertain != selections.end() ? *uncertain : selections.front();
    }
    if (std::any_of(selections.begin(), selections.end(), [&](const Selection& selection) {
        return !selection.index.is_null() && selection.index != first->index;
    })) {
        return {nullptr, failure("identity_unavailable", "The target GPU has different indices across auto-select backends.")};
    }
    // 自動選択の経路が変わっても、別GPUを指すと分かっている番号は渡さない。
    for (const auto* listing : listings) {
        if (listing->terminal.is_null()) continue;
        bool found = false;
        for (const auto& row : listing->terminal.at("devices")) {
            if (row.at("encoder_device_index") != first->index) continue;
            if (found || compare(target, identity(row)) != Match::same) {
                return {nullptr, failure("identity_unavailable", "Auto select could not identify the target GPU uniquely.")};
            }
            found = true;
        }
    }
    return *first;
}

}

void test_encoders(Json& gpus, Json& probe_devices, const fs::path& probeDir, std::chrono::milliseconds timeout, bool encode_test) {
    if (gpus.empty()) return;
    std::vector<Identity> known;
    known.reserve(gpus.size());
    for (const auto& gpu : gpus) known.push_back(identity(gpu.at("identity")));
    const auto input = encode_test ? nv12_input() : std::string{};

    // 一覧は診断子とバックエンドの組み合わせごとに一度だけ取得する。
    std::map<std::pair<std::string, std::string>, ProbeResult> cache;
    for (size_t i = 0; i < gpus.size(); ++i) {
        auto& gpu = gpus[i];
        for (const auto& encoder : encoders) {
            auto& summary = gpu["encoders"][encoder.name];
            if (gpu.at("vendor") != encoder.vendor) {
                summary = {{"status", "not_applicable"}};
                continue;
            }

            const auto path = probeDir / (std::string(encoder.executable) + executable_suffix);
            auto backends = Json::object();
            const Json* nvenc_device = nullptr;
            std::vector<Selection> selections;
            std::vector<const ProbeResult*> listings;
            for (const auto* backend : encoder.backends) {
                const auto key = std::make_pair(std::string(encoder.name), std::string(backend));
                auto it = cache.find(key);
                if (it == cache.end()) {
                    it = cache.emplace(key, run_probe(path, {"--probe-devices", "--backend", backend}, {}, timeout, "devices")).first;
                    probe_devices[encoder.name][backend] = {{"elapsed_ms", it->second.elapsed_ms}, {"gpu_ids", Json::array()}};
                }
                probe_devices[encoder.name][backend]["gpu_ids"].push_back(gpu.at("id"));
                const auto& listing = it->second;
                auto selection = !listing.terminal.is_null() && listing.terminal.at("backend") != backend
                    ? Selection{nullptr, failure("protocol_error", "The device list has an unexpected backend.")}
                    : select_device(listing, known[i], known, encode_test);
                if (std::string_view(encoder.name) == "nvenc") {
                    nvenc_device = selection.device;
                    if (!nvenc_device && encode_test && !listing.terminal.is_null() && listing.terminal.at("backend") == backend) {
                        // エンコード試験の対象外でも、一意に照合できたGPUの情報は表示する。
                        nvenc_device = select_device(listing, known[i], known, false).device;
                    }
                }
                // PCI IDだけの表示名は、一意に照合できた子の最初の有効な名前で補う。
                if (text_value(gpu, "name_source") == "pci_id" && !selection.name.empty()) {
                    gpu["name"] = selection.name;
                    gpu["name_source"] = encoder.name;
                }
                if (encode_test) {
                    listings.push_back(&listing);
                    selections.push_back(std::move(selection));
                    backends[backend] = run_backend(path, encoder, backend, selections.back(), known[i], known, input, timeout);
                } else {
                    backends[backend] = query_backend(selection);
                }
            }

            summary = {{"status", backends.at(encoder.backends.front()).at("status")}, {"backends", std::move(backends)}};
            if (std::string_view(encoder.name) == "nvenc") {
                for (const auto* key : {"cuda_compute_capability", "driver_version"}) {
                    const auto value = nvenc_device ? text_value(*nvenc_device, key) : std::string_view{};
                    summary[key] = value.empty() ? Json(nullptr) : Json(value);
                }
            }
            if (!encode_test) {
                // 既定の照会は各明示バックエンドの結果を表示し、autoの選択は推測しない。
                const auto& results = summary.at("backends");
                for (const auto* status : {"available", "partial", "failed", "unverified"}) {
                    if (std::any_of(results.begin(), results.end(), [&](const Json& result) { return result.at("status") == status; })) {
                        summary["status"] = status;
                        break;
                    }
                }
            } else if (encoder.backends.size() > 1) {
                const auto selection = auto_selection(selections, listings, known[i]);
                auto result = run_backend(path, encoder, "auto", selection, known[i], known, input, timeout);
                Json selected = Json::object();
                for (const auto* codec : codecs) {
                    if (result.at("details").contains(codec)) {
                        selected[codec] = result.at("details").at(codec).at("backend_used");
                    }
                }
                summary["status"] = result.at("status");
                summary["auto"] = std::move(selected);
                summary["auto_result"] = std::move(result);
            }
        }
    }
}
