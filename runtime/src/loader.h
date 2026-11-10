#pragma once
#include <cstdint>
#include <filesystem>

bool LoadGameImage(const std::filesystem::path& root, uint32_t& entry);
bool SetupLowMemory(const std::filesystem::path& root);

#include <vector>
// Pristine bytes of every pre-linked REL section (guest home address -> data), for OSLink resets.
struct PristineSection { uint32_t addr; std::vector<uint8_t> data; };
extern std::vector<PristineSection> g_pristineModules;
