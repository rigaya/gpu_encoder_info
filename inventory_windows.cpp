#include "inventory.h"
#include "text_encoding.h"
#include "rgy_gpu_inventory.h"

#include <windows.h>
#include <dxgi.h>
#include <d3d11.h>
#include <initguid.h>
#include <dxcore.h>
#include <setupapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;
using nlohmann::json;
using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;

const char* vendor_name(unsigned vendor) {
    switch (vendor) {
    case 0x10de: return "nvidia";
    case 0x8086: return "intel";
    case 0x1002: return "amd";
    default: return nullptr;
    }
}

std::string fallback_name(unsigned vendor, unsigned device) {
    const char* brand = vendor == 0x10de ? "NVIDIA" : vendor == 0x8086 ? "Intel" : "AMD";
    char id[16] = {};
    std::snprintf(id, sizeof(id), "%04x:%04x", vendor, device);
    return std::string(brand) + " (" + id + ")";
}

template<class T>
json optional_value(const std::optional<T>& value) {
    return value ? json(*value) : json(nullptr);
}

void issue(json& diagnostics, std::string& status, const char* source, const char* reason,
           const char* message, json details = nullptr) {
    json entry = {{"source", source}, {"reason", reason}, {"message", message}};
    if (!details.is_null()) entry["details"] = std::move(details);
    diagnostics.push_back(std::move(entry));
    if (status == "complete") status = "partial";
}

struct Adapter {
    unsigned vendor;
    unsigned device;
    std::string name;
    std::string source;
    std::optional<LUID> luid;
    std::optional<std::string> bdf;
    std::optional<uint64_t> dedicated;
    std::optional<uint64_t> shared;
    std::optional<bool> integrated;
};

bool same_luid(const LUID& first, const LUID& second) {
    return first.LowPart == second.LowPart && first.HighPart == second.HighPart;
}

void exclude_adapter(const Adapter& entry, const char* reason, std::vector<LUID>& excluded, json& diagnostics) {
    excluded.push_back(*entry.luid);
    json details = {
        {"name", entry.name.empty() ? fallback_name(entry.vendor, entry.device) : entry.name},
        {"vendor_id", entry.vendor}, {"device_id", entry.device},
        {"luid", rgy_gpu_inventory::luid_string(*entry.luid)}, {"reason", reason}
    };
    if (entry.bdf) details["pci_bdf"] = *entry.bdf;
    diagnostics.push_back({{"source", entry.source}, {"reason", "adapter_excluded"}, {"details", std::move(details)}});
}

bool accept_pci_address(Adapter& entry, const std::vector<Adapter>& adapters, std::vector<LUID>& excluded, json& diagnostics) {
    UINT bus = 0, device = 0, function = 0;
    if (!rgy_gpu_inventory::query_adapter_bdf(*entry.luid, bus, device, function)) return true;

    // リモートデスクトップの仮想アダプターが返す範囲外のアドレスを除外する。
    entry.bdf = rgy_gpu_inventory::format_pci_bdf(0, bus, device, function);
    if (!entry.bdf) {
        exclude_adapter(entry, "invalid_pci_address", excluded, diagnostics);
        return false;
    }
    // LUIDが異なっても同一のPCIデバイスなら先に登録した行を使う。
    if (std::any_of(adapters.begin(), adapters.end(), [&](const Adapter& existing) { return existing.bdf == entry.bdf; })) {
        exclude_adapter(entry, "duplicate_pci_address", excluded, diagnostics);
        return false;
    }
    return true;
}

bool list_dxgi(std::vector<Adapter>& adapters, std::vector<LUID>& excluded, json& diagnostics, std::string& status) {
    ComPtr<IDXGIFactory1> factory;
    const HRESULT factoryResult = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(factoryResult)) {
        issue(diagnostics, status, "dxgi", "enumeration_failed", "Could not create a DXGI factory.",
            {{"api", "CreateDXGIFactory1"}, {"code", static_cast<uint32_t>(factoryResult)}});
        return false;
    }

    const Module d3d11(LoadLibraryEx(_T("d3d11.dll"), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    const auto create_device = d3d11
        ? reinterpret_cast<decltype(&D3D11CreateDevice)>(GetProcAddress(d3d11.get(), "D3D11CreateDevice")) : nullptr;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};

    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT result = factory->EnumAdapters1(i, adapter.GetAddressOf());
        if (result == DXGI_ERROR_NOT_FOUND) return true;
        if (FAILED(result)) {
            issue(diagnostics, status, "dxgi", "enumeration_failed", "Could not continue listing DXGI adapters.",
                {{"api", "IDXGIFactory1::EnumAdapters1"}, {"code", static_cast<uint32_t>(result)}, {"index", i}});
            return false;
        }
        DXGI_ADAPTER_DESC1 desc{};
        const HRESULT descResult = adapter->GetDesc1(&desc);
        if (FAILED(descResult)) {
            issue(diagnostics, status, "dxgi", "enumeration_failed", "Could not read DXGI adapter information.",
                {{"api", "IDXGIAdapter1::GetDesc1"}, {"code", static_cast<uint32_t>(descResult)}, {"index", i}});
            continue;
        }
        if (!vendor_name(desc.VendorId)) continue;
        Adapter entry{desc.VendorId, desc.DeviceId, to_utf8(desc.Description), "dxgi", desc.AdapterLuid, std::nullopt,
            static_cast<uint64_t>(desc.DedicatedVideoMemory), static_cast<uint64_t>(desc.SharedSystemMemory), std::nullopt};

        // RDPやWARPの仮想アダプターをGPUの行に含めない。
        if (desc.Flags & (DXGI_ADAPTER_FLAG_SOFTWARE | DXGI_ADAPTER_FLAG_REMOTE)) {
            exclude_adapter(entry, (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "software" : "remote", excluded, diagnostics);
            continue;
        }
        if (std::any_of(adapters.begin(), adapters.end(),
                [&](const Adapter& existing) { return existing.luid && same_luid(*existing.luid, desc.AdapterLuid); })) continue;

        // 子と同じ機能レベルで実アダプターのデバイス作成を確かめ、直後に解放する。
        {
            ComPtr<ID3D11Device> device;
            if (!create_device || FAILED(create_device(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                    levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, device.GetAddressOf(), nullptr, nullptr))) {
                exclude_adapter(entry, "d3d11_unavailable", excluded, diagnostics);
                continue;
            }
        }
        if (accept_pci_address(entry, adapters, excluded, diagnostics)) adapters.push_back(std::move(entry));
    }
}

template<class T>
std::optional<T> dxcore_property(IDXCoreAdapter* adapter, DXCoreAdapterProperty property) {
    T value{};
    if (FAILED(adapter->GetProperty(property, &value))) return std::nullopt;
    return value;
}

std::string dxcore_name(IDXCoreAdapter* adapter) {
    size_t bytes = 0;
    if (FAILED(adapter->GetPropertySize(DXCoreAdapterProperty::DriverDescription, &bytes)) || bytes == 0 || bytes > 65536)
        return {};
    std::string description(bytes, '\0');
    if (FAILED(adapter->GetProperty(DXCoreAdapterProperty::DriverDescription, bytes, description.data()))) return {};
    const auto end = description.find('\0');
    if (end != std::string::npos) description.resize(end);
    return description;
}

bool list_dxcore(std::vector<Adapter>& adapters, std::vector<LUID>& excluded, json& diagnostics, std::string& status) {
    const Module library(LoadLibraryEx(_T("dxcore.dll"), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!library) {
        const auto error = GetLastError();
        if (error != ERROR_MOD_NOT_FOUND) {
            issue(diagnostics, status, "dxcore", "library_load_failed", "Could not load the DXCore library.",
                {{"api", "LoadLibraryEx"}, {"code", error}});
        }
        return false;
    }
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = reinterpret_cast<CreateFactory>(GetProcAddress(library.get(), "DXCoreCreateAdapterFactory"));
    if (!create) {
        issue(diagnostics, status, "dxcore", "symbol_missing", "Could not find the DXCore factory function.",
            {{"api", "GetProcAddress"}, {"code", GetLastError()}});
        return false;
    }
    ComPtr<IDXCoreAdapterFactory> factory;
    const auto factoryResult = create(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(factoryResult)) {
        issue(diagnostics, status, "dxcore", "enumeration_failed", "Could not create a DXCore factory.",
            {{"api", "DXCoreCreateAdapterFactory"}, {"code", static_cast<uint32_t>(factoryResult)}});
        return false;
    }

    // 描画アダプターのメモリー容量は最初の列挙元から取得し、統合型かどうかだけを補完する。
    for (auto& entry : adapters) {
        ComPtr<IDXCoreAdapter> adapter;
        if (SUCCEEDED(factory->GetAdapterByLuid(*entry.luid, IID_PPV_ARGS(adapter.GetAddressOf())))) {
            entry.integrated = dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsIntegrated);
        }
    }

    // ハードウェア種別を問い合わせ、従来の環境も描画属性による照会で補う。
    const GUID attributes[] = {DXCORE_HARDWARE_TYPE_ATTRIBUTE_GPU,
        DXCORE_ADAPTER_ATTRIBUTE_D3D11_GRAPHICS, DXCORE_ADAPTER_ATTRIBUTE_D3D12_GRAPHICS};
    bool listed = false;
    HRESULT listResult = S_OK;
    for (const auto& attribute : attributes) {
        ComPtr<IDXCoreAdapterList> list;
        listResult = factory->CreateAdapterList(1, &attribute, IID_PPV_ARGS(list.GetAddressOf()));
        if (FAILED(listResult)) continue;
        listed = true;
        const auto count = list->GetAdapterCount();
        for (uint32_t i = 0; i < count; ++i) {
            ComPtr<IDXCoreAdapter> adapter;
            const auto result = list->GetAdapter(i, IID_PPV_ARGS(adapter.GetAddressOf()));
            if (FAILED(result)) {
                issue(diagnostics, status, "dxcore", "enumeration_failed", "Could not get the DXCore adapter.",
                    {{"api", "IDXCoreAdapterList::GetAdapter"}, {"code", static_cast<uint32_t>(result)}, {"index", i}});
                continue;
            }
            if (dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsHardware) != true) continue;
            auto hardware = dxcore_property<DXCoreHardwareID>(adapter.Get(), DXCoreAdapterProperty::HardwareID);
            if (!hardware) {
                const auto parts = dxcore_property<DXCoreHardwareIDParts>(adapter.Get(), DXCoreAdapterProperty::HardwareIDParts);
                if (parts) hardware = DXCoreHardwareID{parts->vendorID, parts->deviceID, parts->subSystemID, parts->revisionID};
            }
            if (!hardware || !vendor_name(hardware->vendorID)) continue;
            const auto luid = dxcore_property<LUID>(adapter.Get(), DXCoreAdapterProperty::InstanceLuid);
            if (!luid) {
                issue(diagnostics, status, "dxcore", "identity_unavailable", "Could not read the DXCore adapter LUID.",
                    {{"vendor_id", hardware->vendorID}, {"device_id", hardware->deviceID}});
                continue;
            }
            // 描画属性の照会でDXGIから除外した仮想アダプターを追加し直さない。
            if (std::any_of(excluded.begin(), excluded.end(),
                    [&](const LUID& entry) { return same_luid(entry, *luid); })) continue;
            const auto match = std::find_if(adapters.begin(), adapters.end(),
                [&](const Adapter& entry) { return entry.luid && same_luid(*entry.luid, *luid); });
            if (match != adapters.end()) {
                if (!match->integrated) match->integrated = dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsIntegrated);
                continue;
            }
            Adapter entry{hardware->vendorID, hardware->deviceID, dxcore_name(adapter.Get()), "dxcore",
                luid, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
            if (!accept_pci_address(entry, adapters, excluded, diagnostics)) continue;
            entry.dedicated = dxcore_property<uint64_t>(adapter.Get(), DXCoreAdapterProperty::DedicatedAdapterMemory);
            entry.shared = dxcore_property<uint64_t>(adapter.Get(), DXCoreAdapterProperty::SharedSystemMemory);
            entry.integrated = dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsIntegrated);
            adapters.push_back(std::move(entry));
        }
    }
    if (!listed) {
        issue(diagnostics, status, "dxcore", "enumeration_failed", "Could not list GPUs with DXCore.",
            {{"api", "IDXCoreAdapterFactory::CreateAdapterList"}, {"code", static_cast<uint32_t>(listResult)}});
    }
    return listed;
}

std::vector<tstring> setup_strings(HDEVINFO list, SP_DEVINFO_DATA& device, DWORD property, DWORD expectedType) {
    DWORD bytes = 0, type = 0;
    SetupDiGetDeviceRegistryProperty(list, &device, property, &type, nullptr, 0, &bytes);
    if (bytes == 0 || bytes > 65536 || bytes % sizeof(TCHAR) != 0) return {};
    std::vector<TCHAR> buffer(bytes / sizeof(TCHAR));
    if (!SetupDiGetDeviceRegistryProperty(list, &device, property, &type,
            reinterpret_cast<PBYTE>(buffer.data()), bytes, nullptr) || type != expectedType) return {};
    std::vector<tstring> strings;
    auto first = buffer.begin();
    while (first != buffer.end() && *first != _T('\0')) {
        const auto last = std::find(first, buffer.end(), _T('\0'));
        strings.emplace_back(first, last);
        first = last == buffer.end() ? last : last + 1;
    }
    return strings;
}

std::optional<DWORD> setup_dword(HDEVINFO list, SP_DEVINFO_DATA& device, DWORD property) {
    DWORD value = 0, type = 0, size = 0;
    if (!SetupDiGetDeviceRegistryProperty(list, &device, property, &type,
            reinterpret_cast<PBYTE>(&value), sizeof(value), &size) || type != REG_DWORD || size != sizeof(value)) return std::nullopt;
    return value;
}

std::optional<unsigned> pci_id(tstring_view name, tstring_view label) {
    const auto marker = name.find(label);
    if (marker == tstring_view::npos || name.size() < marker + label.size() + 4) return std::nullopt;
    unsigned id = 0;
    for (const auto digit : name.substr(marker + label.size(), 4)) {
        if (digit >= _T('0') && digit <= _T('9')) id = id * 16 + (digit - _T('0'));
        else if (digit >= _T('A') && digit <= _T('F')) id = id * 16 + (digit - _T('A') + 10);
        else return std::nullopt;
    }
    return id;
}

bool is_pci_display_id(const tstring& id) {
    return id.compare(0, 9, _T("PCI\\CC_03")) == 0 || id.find(_T("&CC_03")) != tstring::npos;
}

bool list_pnp(std::vector<Adapter>& adapters, json& diagnostics, std::string& status) {
    const auto list = SetupDiGetClassDevs(nullptr, _T("PCI"), nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (list == INVALID_HANDLE_VALUE) {
        issue(diagnostics, status, "setupapi", "enumeration_failed", "Could not get the list of present PCI devices.",
            {{"api", "SetupDiGetClassDevs"}, {"code", GetLastError()}});
        return false;
    }
    const std::unique_ptr<void, decltype(&SetupDiDestroyDeviceInfoList)> listGuard(list, SetupDiDestroyDeviceInfoList);
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA device{};
        device.cbSize = sizeof(device);
        if (!SetupDiEnumDeviceInfo(list, i, &device)) {
            const auto error = GetLastError();
            if (error == ERROR_NO_MORE_ITEMS) return true;
            issue(diagnostics, status, "setupapi", "enumeration_failed", "Could not continue listing PCI devices.",
                {{"api", "SetupDiEnumDeviceInfo"}, {"code", error}, {"index", i}});
            return false;
        }
        const auto ids = setup_strings(list, device, SPDRP_HARDWAREID, REG_MULTI_SZ);
        if (ids.empty() || ids.front().compare(0, 4, _T("PCI\\")) != 0) continue;
        const auto vendor = pci_id(ids.front(), _T("VEN_"));
        const auto chip = pci_id(ids.front(), _T("&DEV_"));
        if (!vendor || !chip || !vendor_name(*vendor)) continue;
        const auto compatible = setup_strings(list, device, SPDRP_COMPATIBLEIDS, REG_MULTI_SZ);
        if (!std::any_of(ids.begin(), ids.end(), is_pci_display_id)
                && !std::any_of(compatible.begin(), compatible.end(), is_pci_display_id)) continue;
        const auto bus = setup_dword(list, device, SPDRP_BUSNUMBER);
        const auto address = setup_dword(list, device, SPDRP_ADDRESS);
        const auto bdf = bus && address
            ? rgy_gpu_inventory::format_pci_bdf(0, *bus, HIWORD(*address), LOWORD(*address)) : std::nullopt;

        // 同じ製品番号から装置の一致を推定すると、同型の別カードを取り違える。
        const auto sameAddress = [&](const Adapter& entry) { return bdf && entry.bdf == bdf; };
        const auto match = std::find_if(adapters.begin(), adapters.end(), sameAddress);
        const bool unique = match != adapters.end() && std::find_if(match + 1, adapters.end(), sameAddress) == adapters.end();
        if (unique && match->vendor == *vendor && match->device == *chip) continue;
        const auto unlocated = [&](const Adapter& entry) {
            return !entry.bdf && entry.vendor == *vendor && entry.device == *chip;
        };
        if (!bdf || match != adapters.end() || std::any_of(adapters.begin(), adapters.end(), unlocated)) {
            issue(diagnostics, status, "setupapi", "identity_unavailable", "Could not uniquely match the PCI display device to a graphics adapter.",
                {{"vendor_id", *vendor}, {"device_id", *chip}, {"pci_bdf", optional_value(bdf)}, {"hardware_id", to_utf8(ids.front())}});
            continue;
        }

        auto names = setup_strings(list, device, SPDRP_FRIENDLYNAME, REG_SZ);
        if (names.empty()) names = setup_strings(list, device, SPDRP_DEVICEDESC, REG_SZ);
        adapters.push_back({*vendor, *chip, names.empty() ? std::string() : to_utf8(names.front()), "pnp",
            std::nullopt, bdf, std::nullopt, std::nullopt, std::nullopt});
    }
}

std::optional<uint64_t> dedicated_memory_usage(const Adapter& entry) {
    if (!entry.luid || entry.dedicated.value_or(0) == 0) return std::nullopt;

    // LUIDに対応するGPU全体の統計から、専用セグメントに常駐するバイト数を合計する。
    D3DKMT_QUERYSTATISTICS query = {};
    query.AdapterLuid = *entry.luid;
    query.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    if (D3DKMTQueryStatistics(&query) != 0) return std::nullopt;
    const auto count = query.QueryResult.AdapterInformation.NbSegments;
    std::optional<uint64_t> used;
    query.Type = D3DKMT_QUERYSTATISTICS_SEGMENT;
    for (ULONG i = 0; i < count; ++i) {
        query.QuerySegment.SegmentId = i;
        query.QueryResult = {};
        if (D3DKMTQueryStatistics(&query) != 0) return std::nullopt;
        const auto& segment = query.QueryResult.SegmentInformation;
        if (segment.Aperture) continue;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_9)
        if (segment.SegmentProperties.SystemMemory && !segment.SegmentProperties.PopulatedByReservedDDRByFirmware) continue;
#endif
        const auto sum = used.value_or(0);
        if (segment.BytesResident > UINT64_MAX - sum) return std::nullopt;
        used = sum + segment.BytesResident;
    }
    return used;
}

json adapter_json(const Adapter& entry) {
    const bool uma = entry.integrated == true;
    const bool discrete = entry.integrated == false;
    const auto used = dedicated_memory_usage(entry);
    json memory = {
        {"kind", uma ? "uma" : discrete ? "discrete" : "unknown"},
        {"dedicated_bytes", discrete ? optional_value(entry.dedicated) : json(nullptr)},
        {"shared_bytes", optional_value(entry.shared)},
        {"reserved_bytes", uma ? optional_value(entry.dedicated) : json(nullptr)},
        {"source", entry.source == "pnp" ? json(nullptr) : json(entry.source)},
        {"used_bytes", optional_value(used)},
        {"usage_source", used ? json("d3dkmt") : json(nullptr)}
    };
    if (entry.integrated) memory["kind_source"] = "dxcore";
    if (!entry.integrated && entry.dedicated) memory["reported_dedicated_bytes"] = *entry.dedicated;
    const auto luid = entry.luid ? json(rgy_gpu_inventory::luid_string(*entry.luid)) : json(nullptr);
    json result = {
        {"name", entry.name.empty() ? fallback_name(entry.vendor, entry.device) : entry.name},
        {"vendor", vendor_name(entry.vendor)}, {"vendor_id", entry.vendor}, {"device_id", entry.device}, {"source", entry.source},
        {"identity", {{"pci_bdf", optional_value(entry.bdf)}, {"luid", luid}, {"drm_render_node", nullptr}}},
        {"vram", std::move(memory)}
    };
    if (entry.name.empty()) result["name_source"] = "pci_id";
    return result;
}

}

void inventory_windows(nlohmann::json& gpus, nlohmann::json& diagnostics, std::string& status) {
    std::vector<Adapter> adapters;
    std::vector<LUID> excluded;
    const bool dxgi = list_dxgi(adapters, excluded, diagnostics, status);
    const bool dxcore = list_dxcore(adapters, excluded, diagnostics, status);
    const bool pnp = list_pnp(adapters, diagnostics, status);
    for (const auto& entry : adapters) {
        if (entry.luid && !entry.bdf) {
            issue(diagnostics, status, "d3dkmt", "identity_unavailable", "Could not read the adapter PCI address.",
                {{"luid", rgy_gpu_inventory::luid_string(*entry.luid)}});
        }
        gpus.push_back(adapter_json(entry));
    }
    if (!dxgi && !dxcore && !pnp && adapters.empty()) status = "failed";
}
