#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "json/json.hpp"

struct ProbeResult {
    nlohmann::json terminal;
    nlohmann::json failure;
    double elapsed_ms = 0;
};

// 子の最終行と、親が観測した起動・通信の失敗をそれぞれ返す。
ProbeResult run_probe(const std::filesystem::path& executable, const std::vector<std::string>& args,
    std::string_view input, std::chrono::milliseconds timeout, std::string_view expectedType);

std::filesystem::path executable_directory();
