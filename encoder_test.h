#pragma once

#include <chrono>
#include <filesystem>

#include "json/json.hpp"

// 一覧が確定したGPUを、対応する診断子で順に試験する。
void test_encoders(nlohmann::json& gpus, nlohmann::json& probe_devices, const std::filesystem::path& probeDir, std::chrono::milliseconds timeout);
