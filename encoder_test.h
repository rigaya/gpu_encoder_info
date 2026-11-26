#pragma once

#include <chrono>
#include <filesystem>

#include "json/json.hpp"

// 一覧が確定したGPUの機能を照会し、指定された場合は実エンコードする。
void test_encoders(nlohmann::json& gpus, nlohmann::json& probe_devices, const std::filesystem::path& probeDir, std::chrono::milliseconds timeout, bool encode_test);
