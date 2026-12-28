// Reads the files a match loads (fighters, stages, menus) once in the background, so they come from the system's file
// cache later. The game's own reads block it, as the recompiled code expects them done at once: on a slow disk (or
// behind a virus scanner that checks each file on its first read) every load stuttered (RecompLauncher report, P+:
// 74 % speed while loading, 95 % otherwise). Idle disk priority: the game's own reads go first.
// Only the system cache changes; the game's load order and timing rules, which online play depends on, do not.
#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

namespace filewarm
{
    // Host files in the order to read them. Returns at once. PM_NO_WARM=1: off.
    void Start(std::vector<std::filesystem::path> files);
}
