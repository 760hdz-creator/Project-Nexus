#pragma once
// Mod builds (PM_PPLUS family): where the mod's SD card folder lives on the host, from CMake
// (PM_MOD_SD = SD root under the repo root, UTF-8; PM_MOD_DIR = the mod's folder on that SD).
// Project+: "<P+ package>/Project+ v3.2.1 (Wii)" + "Project+"; REX: "<REX package>/<same>" + "rex_".
#ifdef PM_PPLUS
#include <cstdlib>
#include <filesystem>

extern std::filesystem::path g_root;

namespace modpaths
{
    inline std::filesystem::path SdRoot()
    {
        if (const char* env = std::getenv("PM_SD_DIR"))
            return std::filesystem::path(env);
        return g_root / std::filesystem::u8path(PM_MOD_SD);
    }
    inline std::filesystem::path Pf()
    {
        if (const char* env = std::getenv("PM_PF_DIR"))
            return std::filesystem::path(env);
        return SdRoot() / PM_MOD_DIR / "pf";
    }
}
#endif
