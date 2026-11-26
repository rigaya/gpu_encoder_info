#include "inventory.h"
#include "rgy_gpu_inventory.h"

#include <windows.h>
#include <dxgi.h>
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

std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string result(static_cast<size_t>(bytes), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), bytes, nullptr, nullptr) != bytes) {
        return {};
    }
    return result;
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

bool same_luid(const std::optional<LUID>& first, const LUID& second) {
    return first && first->LowPart == second.LowPart && first->HighPart == second.HighPart;
}

bool list_dxgi(std::vector<Adapter>& adapters, json& diagnostics, std::string& status) {
    ComPtr<IDXGIFactory1> factory;
    const HRESULT factoryResult = CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(factoryResult)) {
        issue(diagnostics, status, "dxgi", "enumeration_failed", "DXGIファクトリーを作成できませんでした。",
            {{"api", "CreateDXGIFactory1"}, {"code", static_cast<uint32_t>(factoryResult)}});
        return false;
    }

    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT result = factory->EnumAdapters1(i, adapter.GetAddressOf());
        if (result == DXGI_ERROR_NOT_FOUND) return true;
        if (FAILED(result)) {
            issue(diagnostics, status, "dxgi", "enumeration_failed", "DXGIアダプター列挙を継続できませんでした。",
                {{"api", "IDXGIFactory1::EnumAdapters1"}, {"code", static_cast<uint32_t>(result)}, {"index", i}});
            return false;
        }
        DXGI_ADAPTER_DESC1 desc{};
        const HRESULT descResult = adapter->GetDesc1(&desc);
        if (FAILED(descResult)) {
            issue(diagnostics, status, "dxgi", "enumeration_failed", "DXGIアダプターの情報を取得できませんでした。",
                {{"api", "IDXGIAdapter1::GetDesc1"}, {"code", static_cast<uint32_t>(descResult)}, {"index", i}});
            continue;
        }
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || !vendor_name(desc.VendorId)) continue;
        const auto duplicate = std::find_if(adapters.begin(), adapters.end(),
            [&](const Adapter& entry) { return same_luid(entry.luid, desc.AdapterLuid); });
        if (duplicate != adapters.end()) continue;
        adapters.push_back({desc.VendorId, desc.DeviceId, utf8(desc.Description), "dxgi", desc.AdapterLuid,
            rgy_gpu_inventory::pci_bdf_from_luid(desc.AdapterLuid), static_cast<uint64_t>(desc.DedicatedVideoMemory),
            static_cast<uint64_t>(desc.SharedSystemMemory), std::nullopt});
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

bool list_dxcore(std::vector<Adapter>& adapters, json& diagnostics, std::string& status) {
    using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;
    const Module library(LoadLibraryExW(L"dxcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32), FreeLibrary);
    if (!library) {
        const auto error = GetLastError();
        if (error != ERROR_MOD_NOT_FOUND) {
            issue(diagnostics, status, "dxcore", "library_load_failed", "DXCoreライブラリーを読み込めませんでした。",
                {{"api", "LoadLibraryExW"}, {"code", error}});
        }
        return false;
    }
    using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = reinterpret_cast<CreateFactory>(GetProcAddress(library.get(), "DXCoreCreateAdapterFactory"));
    if (!create) {
        issue(diagnostics, status, "dxcore", "symbol_missing", "DXCoreファクトリーの関数を取得できませんでした。",
            {{"api", "GetProcAddress"}, {"code", GetLastError()}});
        return false;
    }
    ComPtr<IDXCoreAdapterFactory> factory;
    const auto factoryResult = create(IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(factoryResult)) {
        issue(diagnostics, status, "dxcore", "enumeration_failed", "DXCoreファクトリーを作成できませんでした。",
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
                issue(diagnostics, status, "dxcore", "enumeration_failed", "DXCoreアダプターを取得できませんでした。",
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
                issue(diagnostics, status, "dxcore", "identity_unavailable", "DXCoreアダプターのLUIDを取得できませんでした。",
                    {{"vendor_id", hardware->vendorID}, {"device_id", hardware->deviceID}});
                continue;
            }
            const auto match = std::find_if(adapters.begin(), adapters.end(),
                [&](const Adapter& entry) { return same_luid(entry.luid, *luid); });
            if (match != adapters.end()) {
                if (!match->integrated) match->integrated = dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsIntegrated);
                continue;
            }
            adapters.push_back({hardware->vendorID, hardware->deviceID, dxcore_name(adapter.Get()), "dxcore",
                luid, rgy_gpu_inventory::pci_bdf_from_luid(*luid),
                dxcore_property<uint64_t>(adapter.Get(), DXCoreAdapterProperty::DedicatedAdapterMemory),
                dxcore_property<uint64_t>(adapter.Get(), DXCoreAdapterProperty::SharedSystemMemory),
                dxcore_property<bool>(adapter.Get(), DXCoreAdapterProperty::IsIntegrated)});
        }
    }
    if (!listed) {
        issue(diagnostics, status, "dxcore", "enumeration_failed", "DXCoreでGPU一覧を作成できませんでした。",
            {{"api", "IDXCoreAdapterFactory::CreateAdapterList"}, {"code", static_cast<uint32_t>(listResult)}});
    }
    return listed;
}

std::vector<std::wstring> setup_strings(HDEVINFO list, SP_DEVINFO_DATA& device, DWORD property, DWORD expectedType) {
    DWORD bytes = 0, type = 0;
    SetupDiGetDeviceRegistryPropertyW(list, &device, property, &type, nullptr, 0, &bytes);
    if (bytes == 0 || bytes > 65536 || bytes % sizeof(wchar_t) != 0) return {};
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t));
    if (!SetupDiGetDeviceRegistryPropertyW(list, &device, property, &type,
            reinterpret_cast<PBYTE>(buffer.data()), bytes, nullptr) || type != expectedType) return {};
    std::vector<std::wstring> strings;
    auto first = buffer.begin();
    while (first != buffer.end() && *first != L'\0') {
        const auto last = std::find(first, buffer.end(), L'\0');
        strings.emplace_back(first, last);
        first = last == buffer.end() ? last : last + 1;
    }
    return strings;
}

std::optional<DWORD> setup_dword(HDEVINFO list, SP_DEVINFO_DATA& device, DWORD property) {
    DWORD value = 0, type = 0, size = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(list, &device, property, &type,
            reinterpret_cast<PBYTE>(&value), sizeof(value), &size) || type != REG_DWORD || size != sizeof(value)) return std::nullopt;
    return value;
}

std::optional<unsigned> pci_id(std::wstring_view name, std::wstring_view label) {
    const auto marker = name.find(label);
    if (marker == std::wstring_view::npos || name.size() < marker + label.size() + 4) return std::nullopt;
    unsigned id = 0;
    for (const auto digit : name.substr(marker + label.size(), 4)) {
        if (digit >= L'0' && digit <= L'9') id = id * 16 + (digit - L'0');
        else if (digit >= L'A' && digit <= L'F') id = id * 16 + (digit - L'A' + 10);
        else return std::nullopt;
    }
    return id;
}

bool is_pci_display_id(const std::wstring& id) {
    return id.compare(0, 9, L"PCI\\CC_03") == 0 || id.find(L"&CC_03") != std::wstring::npos;
}

bool list_pnp(std::vector<Adapter>& adapters, json& diagnostics, std::string& status) {
    const auto list = SetupDiGetClassDevsW(nullptr, L"PCI", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (list == INVALID_HANDLE_VALUE) {
        issue(diagnostics, status, "setupapi", "enumeration_failed", "現在存在するPCIデバイスを取得できませんでした。",
            {{"api", "SetupDiGetClassDevsW"}, {"code", GetLastError()}});
        return false;
    }
    const std::unique_ptr<void, decltype(&SetupDiDestroyDeviceInfoList)> listGuard(list, SetupDiDestroyDeviceInfoList);
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA device{};
        device.cbSize = sizeof(device);
        if (!SetupDiEnumDeviceInfo(list, i, &device)) {
            const auto error = GetLastError();
            if (error == ERROR_NO_MORE_ITEMS) return true;
            issue(diagnostics, status, "setupapi", "enumeration_failed", "PCIデバイスの列挙を継続できませんでした。",
                {{"api", "SetupDiEnumDeviceInfo"}, {"code", error}, {"index", i}});
            return false;
        }
        const auto ids = setup_strings(list, device, SPDRP_HARDWAREID, REG_MULTI_SZ);
        if (ids.empty() || ids.front().compare(0, 4, L"PCI\\") != 0) continue;
        const auto vendor = pci_id(ids.front(), L"VEN_");
        const auto chip = pci_id(ids.front(), L"&DEV_");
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
            issue(diagnostics, status, "setupapi", "identity_unavailable", "PCI表示デバイスと描画アダプターを一意に照合できませんでした。",
                {{"vendor_id", *vendor}, {"device_id", *chip}, {"pci_bdf", optional_value(bdf)}, {"hardware_id", utf8(ids.front())}});
            continue;
        }

        auto names = setup_strings(list, device, SPDRP_FRIENDLYNAME, REG_SZ);
        if (names.empty()) names = setup_strings(list, device, SPDRP_DEVICEDESC, REG_SZ);
        adapters.push_back({*vendor, *chip, names.empty() ? std::string() : utf8(names.front()), "pnp",
            std::nullopt, bdf, std::nullopt, std::nullopt, std::nullopt});
    }
}

json adapter_json(const Adapter& entry) {
    const bool uma = entry.integrated == true;
    const bool discrete = entry.integrated == false;
    json memory = {
        {"kind", uma ? "uma" : discrete ? "discrete" : "unknown"},
        {"dedicated_bytes", discrete ? optional_value(entry.dedicated) : json(nullptr)},
        {"shared_bytes", optional_value(entry.shared)},
        {"reserved_bytes", uma ? optional_value(entry.dedicated) : json(nullptr)},
        {"source", entry.source == "pnp" ? json(nullptr) : json(entry.source)}
    };
    if (entry.integrated) memory["kind_source"] = "dxcore";
    if (!entry.integrated && entry.dedicated) memory["reported_dedicated_bytes"] = *entry.dedicated;
    const auto luid = entry.luid ? json(rgy_gpu_inventory::luid_string(*entry.luid)) : json(nullptr);
    return {
        {"name", entry.name.empty() ? fallback_name(entry.vendor, entry.device) : entry.name},
        {"vendor", vendor_name(entry.vendor)}, {"vendor_id", entry.vendor}, {"device_id", entry.device}, {"source", entry.source},
        {"identity", {{"pci_bdf", optional_value(entry.bdf)}, {"luid", luid}, {"drm_render_node", nullptr}}},
        {"vram", std::move(memory)}
    };
}

}

void inventory_windows(nlohmann::json& gpus, nlohmann::json& diagnostics, std::string& status) {
    std::vector<Adapter> adapters;
    const bool dxgi = list_dxgi(adapters, diagnostics, status);
    const bool dxcore = list_dxcore(adapters, diagnostics, status);
    const bool pnp = list_pnp(adapters, diagnostics, status);
    for (const auto& entry : adapters) {
        if (entry.luid && !entry.bdf) {
            issue(diagnostics, status, "d3dkmt", "identity_unavailable", "アダプターのPCIアドレスを取得できませんでした。",
                {{"luid", rgy_gpu_inventory::luid_string(*entry.luid)}});
        }
        gpus.push_back(adapter_json(entry));
    }
    if (!dxgi && !dxcore && !pnp && adapters.empty()) status = "failed";
}
