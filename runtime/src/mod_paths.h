#pragma once
// Mod builds (PM_PPLUS family): where the mod's SD card folder lives on the host, from CMake
// (PM_MOD_SD = SD root under the repo root, UTF-8; PM_MOD_DIR = the mod's folder on that SD).
// Project+: "<P+ package>/Project+ v3.2.1 (Wii)" + "Project+"; REX: "<REX package>/<same>" + "rex_".
#ifdef PM_PPLUS
#include <cctype>
#include <cstdlib>
#include <string>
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
    // The Wii SD card is FAT (case-insensitive); mod code asks for paths in any case. Case-sensitive hosts
    // (Linux) resolve each missing component under `base` by a case-insensitive directory match. Paths that do
    // not exist at all come back unchanged (writes create them as asked).
    inline std::filesystem::path ResolveCase(const std::filesystem::path& base, const std::filesystem::path& rel)
    {
        namespace fs = std::filesystem;
        std::error_code ec;
        fs::path p = base / rel;
#ifndef _WIN32
        if (fs::exists(p, ec))
            return p;
        auto lower = [](std::string s) { for (auto& c : s) c = char(std::tolower((unsigned char)c)); return s; };
        fs::path cur = base;
        for (const fs::path& part : rel)
        {
            fs::path next = cur / part;
            if (!fs::exists(next, ec))
                for (const auto& e : fs::directory_iterator(cur, ec))
                    if (lower(e.path().filename().string()) == lower(part.string()))
                    {
                        next = e.path();
                        break;
                    }
            cur = next;
        }
        return cur;
#else
        return p;
#endif
    }
}
#endif
