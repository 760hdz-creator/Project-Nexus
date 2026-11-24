#pragma once
#include <filesystem>
#include "ppc_recomp_shared.h"

// The recompiled game code: game.dll / game.so next to the executable (game_abi.h).
namespace game
{
    bool Load(const std::filesystem::path& dir); // prints why and returns false on failure
    size_t FillFunctionTable();                  // guest function table: game functions, hooks on top; entry count
    PPCFunc* Start();
    void ListHooks(); // --list-hooks: "H <addr>" / "O <addr>" lines for records/hooks_<game>.txt
}
