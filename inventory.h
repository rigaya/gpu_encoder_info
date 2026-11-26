#pragma once

#include "json/json.hpp"
#include <chrono>
#include <filesystem>
#include <string>

#ifdef _WIN32
void inventory_windows(nlohmann::json& gpus, nlohmann::json& diagnostics, std::string& status);
#else
void inventory_linux(nlohmann::json& gpus, nlohmann::json& diagnostics, nlohmann::json& probes, std::string& status,
                     const std::filesystem::path& sysfs, const std::filesystem::path& dev,
                     const std::filesystem::path& probe_dir, std::chrono::milliseconds timeout);
#endif
