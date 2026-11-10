#pragma once
#include <cstdint>
#include <filesystem>

bool LoadGameImage(const std::filesystem::path& root, uint32_t& entry);
bool SetupLowMemory(const std::filesystem::path& root);
