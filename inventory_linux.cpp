#include "inventory.h"
#include "probe_process.h"
#include "rgy_gpu_inventory.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

#if __has_include(<drm/amdgpu_drm.h>)
#include <drm/amdgpu_drm.h>
#elif __has_include(<libdrm/amdgpu_drm.h>)
#include <libdrm/amdgpu_drm.h>
#endif
#if __has_include(<drm/i915_drm.h>)
#include <drm/i915_drm.h>
#elif __has_include(<libdrm/i915_drm.h>)
#include <libdrm/i915_drm.h>
#endif
#if __has_include(<drm/xe_drm.h>)
#include <drm/xe_drm.h>
#elif __has_include(<libdrm/xe_drm.h>)
#include <libdrm/xe_drm.h>
#endif

namespace {
using nlohmann::json;
namespace fs = std::filesystem;
namespace gpu = rgy_gpu_inventory;

struct PciDevice {
    std::string bdf;
    fs::path sysfs;
    unsigned vendor = 0;
    unsigned id = 0;
    std::string driver;
    std::string card;
    std::string render;
    bool display_class = false;
};

const char *vendor_name(unsigned vendor) {
    switch (vendor) {
    case 0x10de: return "NVIDIA";
    case 0x8086: return "Intel";
    case 0x1002: return "AMD";
    default: return nullptr;
    }
}

std::optional<uint64_t> read_number(const fs::path& path, int base = 10) {
    std::ifstream in(path);
    std::string value;
    if (!(in >> value)) {
        return std::nullopt;
    }
    std::string_view digits(value);
    if (base == 16 && (digits.substr(0, 2) == "0x" || digits.substr(0, 2) == "0X")) {
        digits.remove_prefix(2);
    }
    uint64_t number = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), number, base);
    return parsed.ec == std::errc() && parsed.ptr == digits.data() + digits.size()
        ? std::optional<uint64_t>(number) : std::nullopt;
}

void diagnostic(json& diagnostics, const char *source, const char *reason, std::string message,
                const std::string& bdf = {}, int code = 0) {
    json row = {{"source", source}, {"reason", reason}, {"message", std::move(message)}};
    if (!bdf.empty()) row["pci_bdf"] = bdf;
    if (code != 0) row["code"] = code;
    diagnostics.push_back(std::move(row));
}

std::vector<fs::path> entries(const fs::path& path, std::error_code& error) {
    std::vector<fs::path> result;
    for (fs::directory_iterator it(path, error), end; !error && it != end; it.increment(error)) {
        result.push_back(it->path());
    }
    std::sort(result.begin(), result.end());
    return result;
}

std::optional<PciDevice> read_pci(const fs::path& path, const std::string& bdf) {
    const auto vendor = read_number(path / "vendor", 16);
    const auto device = read_number(path / "device", 16);
    const auto pci_class = read_number(path / "class", 16);
    if (!vendor || *vendor > 0xffff || !vendor_name(static_cast<unsigned>(*vendor)) || !device || *device > 0xffff) {
        return std::nullopt;
    }
    std::error_code error;
    const auto driver = fs::read_symlink(path / "driver", error);
    return PciDevice{bdf, path, static_cast<unsigned>(*vendor), static_cast<unsigned>(*device),
        error ? std::string() : driver.filename().string(), {}, {}, pci_class && (*pci_class >> 16) == 0x03};
}

using PciNames = std::map<std::pair<unsigned, unsigned>, std::string>;

PciNames load_pci_names(const fs::path& sysfs) {
    std::vector<fs::path> paths = {sysfs / "pci.ids"};
    if (sysfs == "/sys") {
        paths.emplace_back("/usr/share/hwdata/pci.ids");
        paths.emplace_back("/usr/share/misc/pci.ids");
        paths.emplace_back("/usr/share/pci.ids");
    }
    for (const auto& path : paths) {
        std::ifstream in(path);
        if (!in) continue;
        PciNames names;
        unsigned vendor = 0;
        for (std::string line; std::getline(in, line);) {
            if (line.empty() || line.front() == '#') continue;
            const bool device = line.front() == '\t';
            const auto offset = device ? 1u : 0u;
            if (line.size() < offset + 5 || (device && line[offset] == '\t')) continue;
            unsigned id = 0;
            const char *first = line.data() + offset;
            const auto parsed = std::from_chars(first, first + 4, id, 16);
            if (parsed.ec != std::errc() || parsed.ptr != first + 4 || line[offset + 4] != ' ') {
                if (!device) vendor = 0;
                continue;
            }
            if (!device) {
                vendor = id;
                continue;
            }
            const auto pos = line.find_first_not_of(" \t", offset + 4);
            if (vendor_name(vendor) && pos != std::string::npos) {
                names[{vendor, id}] = line.substr(pos);
            }
        }
        return names;
    }
    return {};
}

std::string fallback_name(const PciDevice& device) {
    char suffix[16] = {};
    std::snprintf(suffix, sizeof(suffix), " %04x:%04x", device.vendor, device.id);
    return std::string(vendor_name(device.vendor)) + suffix;
}

struct RenderFd {
    int value = -1;
    ~RenderFd() { if (value >= 0) close(value); }
};

struct MemoryQuery {
    std::optional<uint64_t> total;
    int error = 0;
};

constexpr size_t max_query_bytes = 1024 * 1024;

template<class Region, class MemoryClass, class Size>
MemoryQuery sum_regions(const std::vector<unsigned char>& data, size_t offset, uint32_t count,
                        uint16_t memory_class, MemoryClass region_class, Size size) {
    if (offset > data.size() || count > (data.size() - offset) / sizeof(Region)) {
        return {std::nullopt, EPROTO};
    }
    std::optional<uint64_t> total;
    for (size_t i = 0; i < count; ++i) {
        Region region = {};
        std::memcpy(&region, data.data() + offset + i * sizeof(region), sizeof(region));
        if (region_class(region) != memory_class) continue;
        const uint64_t value = size(region);
        if (value > UINT64_MAX - total.value_or(0)) return {std::nullopt, EOVERFLOW};
        total = total.value_or(0) + value;
    }
    return {total, 0};
}

MemoryQuery intel_memory(int fd, const std::string& driver) {
    if (driver == "xe") {
#ifdef DRM_IOCTL_XE_DEVICE_QUERY
        drm_xe_device_query query = {};
        query.query = DRM_XE_DEVICE_QUERY_MEM_REGIONS;
        if (ioctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) < 0) return {std::nullopt, errno};
        std::vector<unsigned char> data;
        if (query.size < sizeof(drm_xe_query_mem_regions) || query.size > max_query_bytes) return {std::nullopt, EPROTO};
        data.resize(query.size);
        query.data = reinterpret_cast<uintptr_t>(data.data());
        if (ioctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) < 0) return {std::nullopt, errno};
        if (query.size > data.size()) return {std::nullopt, EPROTO};
        data.resize(query.size);
        if (data.size() < sizeof(drm_xe_query_mem_regions)) return {std::nullopt, EPROTO};
        drm_xe_query_mem_regions header = {};
        std::memcpy(&header, data.data(), sizeof(header));
        return sum_regions<drm_xe_mem_region>(data, offsetof(drm_xe_query_mem_regions, mem_regions),
            header.num_mem_regions, DRM_XE_MEM_REGION_CLASS_VRAM,
            [](const auto& r) { return r.mem_class; }, [](const auto& r) { return r.total_size; });
#endif
    } else {
#ifdef DRM_I915_QUERY_MEMORY_REGIONS
        drm_i915_query_item item = {};
        item.query_id = DRM_I915_QUERY_MEMORY_REGIONS;
        drm_i915_query query = {};
        query.num_items = 1;
        query.items_ptr = reinterpret_cast<uintptr_t>(&item);
        if (ioctl(fd, DRM_IOCTL_I915_QUERY, &query) < 0) return {std::nullopt, errno};
        if (item.length < 0) return {std::nullopt, -item.length};
        if (static_cast<size_t>(item.length) < sizeof(drm_i915_query_memory_regions)
            || static_cast<size_t>(item.length) > max_query_bytes) return {std::nullopt, EPROTO};
        std::vector<unsigned char> data(static_cast<size_t>(item.length));
        item.data_ptr = reinterpret_cast<uintptr_t>(data.data());
        if (ioctl(fd, DRM_IOCTL_I915_QUERY, &query) < 0) return {std::nullopt, errno};
        if (item.length < 0) return {std::nullopt, -item.length};
        if (static_cast<size_t>(item.length) > data.size()) return {std::nullopt, EPROTO};
        data.resize(static_cast<size_t>(item.length));
        if (data.size() < sizeof(drm_i915_query_memory_regions)) return {std::nullopt, EPROTO};
        drm_i915_query_memory_regions header = {};
        std::memcpy(&header, data.data(), sizeof(header));
        return sum_regions<drm_i915_memory_region_info>(data, offsetof(drm_i915_query_memory_regions, regions),
            header.num_regions, I915_MEMORY_CLASS_DEVICE,
            [](const auto& r) { return r.region.memory_class; }, [](const auto& r) { return r.probed_size; });
#endif
    }
    return {std::nullopt, ENOTSUP};
}

std::optional<bool> amd_uma(int fd, int& error) {
    if (fd < 0) return std::nullopt;
#ifdef DRM_IOCTL_AMDGPU_INFO
    drm_amdgpu_info_device device = {};
    drm_amdgpu_info query = {};
    query.return_pointer = reinterpret_cast<uintptr_t>(&device);
    query.return_size = sizeof(device);
    query.query = AMDGPU_INFO_DEV_INFO;
    if (ioctl(fd, DRM_IOCTL_AMDGPU_INFO, &query) == 0) {
        return (device.ids_flags & AMDGPU_IDS_FLAGS_FUSION) != 0;
    }
    error = errno;
#else
    error = ENOTSUP;
#endif
    return std::nullopt;
}

void identify_render(const PciDevice& device, const fs::path& sysfs, const fs::path& dev,
                     json& id, json& diagnostics, RenderFd& fd) {
    if (device.render.empty()) return;
    const auto path = dev / "dri" / device.render;
    id["drm_render_node"] = path.string();
    fd.value = open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd.value < 0) {
        const int code = errno;
        const auto reason = (code == EACCES || code == EPERM) ? "permission_denied" : "device_not_visible";
        id["drm_render_access"] = reason;
        diagnostic(diagnostics, "drm", reason, path.string() + ": " + std::strerror(code), device.bdf, code);
        return;
    }
    struct stat info = {};
    const auto actual_bdf = gpu::pci_bdf_from_drm_fd(fd.value, sysfs);
    if (fstat(fd.value, &info) != 0 || !S_ISCHR(info.st_mode) || actual_bdf != device.bdf) {
        id["drm_render_access"] = "identity_unavailable";
        diagnostic(diagnostics, "drm", "identity_unavailable", path.string(), device.bdf);
        close(fd.value);
        fd.value = -1;
        return;
    }
    id["drm_render_access"] = "open";
    id["drm_major"] = major(info.st_rdev);
    id["drm_minor"] = minor(info.st_rdev);
}

void linux_memory(const PciDevice& device, int fd, json& vram, json& diagnostics) {
    if (device.vendor == 0x1002 && device.driver == "amdgpu") {
        const auto bytes = read_number(device.sysfs / "mem_info_vram_total");
        int error = 0;
        const auto uma = amd_uma(fd, error);
        if (bytes) {
            vram["reported_dedicated_bytes"] = *bytes;
            vram["source"] = "amdgpu";
        } else {
            diagnostic(diagnostics, "amdgpu", "vram_unavailable", "Could not read mem_info_vram_total.", device.bdf);
        }
        if (!uma) {
            diagnostic(diagnostics, "amdgpu", "kind_unavailable", "AMDGPU_INFO_DEV_INFO could not identify the memory type.", device.bdf, error);
            return;
        }
        vram["kind"] = *uma ? "uma" : "discrete";
        vram["kind_source"] = "amdgpu";
        if (bytes) vram[*uma ? "reserved_bytes" : "dedicated_bytes"] = *bytes;
    } else if (device.vendor == 0x8086 && (device.driver == "xe" || device.driver == "i915")) {
        const auto info = fd >= 0 ? intel_memory(fd, device.driver) : MemoryQuery{std::nullopt, ENODEV};
        if (info.error != 0) {
            diagnostic(diagnostics, device.driver.c_str(), "vram_unavailable",
                "Could not query device memory regions.", device.bdf, info.error);
            return;
        }
        // 照会に成功し専用領域がなければ、IntelのGPUは共有メモリーとして扱う。
        vram["kind"] = info.total ? "discrete" : "uma";
        vram["kind_source"] = device.driver;
        if (info.total) {
            vram["dedicated_bytes"] = *info.total;
            vram["source"] = device.driver;
        }
    }
}

void cuda_inventory(json& gpus, json& diagnostics, json& probes, const fs::path& probe_dir, std::chrono::milliseconds timeout) {
    if (std::none_of(gpus.begin(), gpus.end(), [](const auto& g) { return g.at("vendor") == "nvidia"; })) return;
    const auto result = run_probe(probe_dir / "nvencc-probe", {"--probe-inventory"}, {}, timeout, "inventory");
    probes["nvenc"] = {{"elapsed_ms", result.elapsed_ms}};
    if (!result.failure.is_null() || (!result.terminal.is_null() && !result.terminal.at("failure").is_null())) {
        auto detail = result.failure.is_null() ? result.terminal.at("failure") : result.failure;
        detail["source"] = "cuda";
        diagnostics.push_back(std::move(detail));
    }
    if (result.terminal.is_null()) return;

    std::map<std::string, std::vector<const json *>> observed;
    for (const auto& row : result.terminal.at("devices")) {
        const auto& bdf = row.at("pci_bdf");
        const auto normalized = bdf.is_string() ? gpu::normalize_pci_bdf(bdf.get_ref<const std::string&>()) : std::nullopt;
        if (!normalized) {
            diagnostic(diagnostics, "cuda", "identity_unavailable", "The CUDA device has no valid PCI address.");
            continue;
        }
        observed[*normalized].push_back(&row);
    }
    for (auto& g : gpus) {
        if (g["vendor"] != "nvidia") continue;
        const auto bdf = g["identity"]["pci_bdf"].get<std::string>();
        const auto found = observed.find(bdf);
        if (found == observed.end() || found->second.size() != 1) {
            diagnostic(diagnostics, "cuda", found == observed.end() ? "device_not_visible" : "identity_unavailable",
                found == observed.end() ? "No CUDA device matches this PCI device." : "Multiple CUDA devices share this PCI address.", bdf);
            continue;
        }
        const auto& row = *found->second.front();
        if (row.at("name").is_string() && !row.at("name").get_ref<const std::string&>().empty()) {
            g["name"] = row.at("name");
            g["name_source"] = "cuda";
        }
        g["identity"]["uuid"] = row.at("uuid");
        auto& vram = g["vram"];
        const auto& bytes = row.at("total_mem_bytes");
        // 属性を返さない旧診断子でも、デバイスから見える総量を保持する。
        const auto integrated = row.value("integrated", json(nullptr));
        if (integrated.is_boolean()) {
            const auto uma = integrated.get<bool>();
            vram["kind"] = uma ? "uma" : "discrete";
            vram["kind_source"] = "cuda";
            vram["source"] = "cuda";
            if (!uma) vram["dedicated_bytes"] = bytes;
        }
        if (!bytes.is_null()) {
            vram["reported_device_bytes"] = bytes;
            vram["source"] = "cuda";
        }
        observed.erase(found);
    }
    for (const auto& entry : observed) {
        diagnostic(diagnostics, "cuda", "identity_unavailable", "Could not match the CUDA device to the PCI list.", entry.first);
    }
}

}

void inventory_linux(json& gpus, json& diagnostics, json& probes, std::string& status, const fs::path& sysfs,
                     const fs::path& dev, const fs::path& probe_dir, std::chrono::milliseconds timeout) {
    std::map<std::string, PciDevice> pci;
    std::error_code pci_error;
    for (const auto& path : entries(sysfs / "bus" / "pci" / "devices", pci_error)) {
        const auto bdf = gpu::normalize_pci_bdf(path.filename().string());
        if (!bdf) continue;
        if (auto device = read_pci(path, *bdf); device) {
            pci.emplace(*bdf, std::move(*device));
        }
    }
    if (pci_error) {
        diagnostic(diagnostics, "sysfs_pci", "enumeration_failed", pci_error.message(), {}, pci_error.value());
        status = "partial";
    }

    std::error_code drm_error;
    for (const auto& path : entries(sysfs / "class" / "drm", drm_error)) {
        const auto node = path.filename().string();
        const bool render = gpu::drm_node_name(node, "renderD");
        if (!render && !gpu::drm_node_name(node, "card")) continue;
        const auto bdf = gpu::pci_bdf_from_device_link(path / "device");
        if (!bdf) continue;
        auto it = pci.find(*bdf);
        if (it == pci.end()) {
            if (auto device = read_pci(path / "device", *bdf); device) {
                it = pci.emplace(*bdf, std::move(*device)).first;
            } else {
                continue;
            }
        }
        auto& selected = render ? it->second.render : it->second.card;
        if (selected.empty()) selected = node;
    }
    if (drm_error && drm_error != std::errc::no_such_file_or_directory) {
        diagnostic(diagnostics, "sysfs_drm", "enumeration_failed", drm_error.message(), {}, drm_error.value());
        status = "partial";
    }
    if (pci_error && pci.empty() && drm_error) status = "failed";

    const auto names = load_pci_names(sysfs);
    for (const auto& [bdf, device] : pci) {
        if (!device.display_class && device.card.empty() && device.render.empty()) continue;
        const auto name = names.find({device.vendor, device.id});
        const char *vendor = device.vendor == 0x10de ? "nvidia" : device.vendor == 0x8086 ? "intel" : "amd";
        json identity = {{"pci_bdf", bdf}, {"luid", nullptr}, {"uuid", nullptr}, {"drm_render_node", nullptr},
            {"drm_card_node", device.card.empty() ? json(nullptr) : json((dev / "dri" / device.card).string())},
            {"drm_major", nullptr}, {"drm_minor", nullptr}, {"drm_render_access", "not_listed"}};
        RenderFd fd;
        identify_render(device, sysfs, dev, identity, diagnostics, fd);
        json vram = {{"kind", "unknown"}, {"dedicated_bytes", nullptr}, {"shared_bytes", nullptr},
            {"reserved_bytes", nullptr}, {"source", nullptr}};
        linux_memory(device, fd.value, vram, diagnostics);
        gpus.push_back({
            {"name", name == names.end() ? fallback_name(device) : name->second},
            {"name_source", name == names.end() ? "pci_id" : "pci.ids"}, {"vendor", vendor},
            {"vendor_id", device.vendor}, {"device_id", device.id}, {"source", device.display_class ? "sysfs_pci" : "sysfs_drm"},
            {"driver", device.driver.empty() ? json(nullptr) : json(device.driver)},
            {"identity", std::move(identity)}, {"vram", std::move(vram)}
        });
    }
    cuda_inventory(gpus, diagnostics, probes, probe_dir, timeout);

    std::error_code error;
    if (sysfs == "/sys" && fs::exists(dev / "dxg", error)) {
        diagnostic(diagnostics, "wsl", "inventory_scope_limited", "WSL virtual GPUs are limited to devices that can be matched using PCI and DRM.");
        if (status == "complete") status = "partial";
    }
}
