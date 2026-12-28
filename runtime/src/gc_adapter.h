// Is Nintendo's GameCube adapter (WUP-028, USB 057E:0337) plugged in? SDL only reads it through its built-in libusb,
// and with libusb on, SDL's controller start-up opens a session with every USB device of the PC. One device that does
// not answer then blocks the launcher before its window shows and the game before its first frame (GitHub #3: the game
// "stopped responding" after 13 s and the launcher did not open). So libusb is only turned on when the adapter is there.
#pragma once
#include <SDL3/SDL_hints.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <cwchar>
#include <vector>
#pragma comment(lib, "cfgmgr32.lib")
#endif

inline bool GcAdapterPresent()
{
#ifdef _WIN32
    // Windows' own device list: no USB traffic.
    constexpr ULONG kFilter = CM_GETIDLIST_FILTER_ENUMERATOR | CM_GETIDLIST_FILTER_PRESENT;
    ULONG len = 0;
    if (CM_Get_Device_ID_List_SizeW(&len, L"USB", kFilter) != CR_SUCCESS || !len)
        return false;
    std::vector<wchar_t> ids(len + 2, 0);
    if (CM_Get_Device_ID_ListW(L"USB", ids.data(), len, kFilter) != CR_SUCCESS)
        return false;
    for (const wchar_t* p = ids.data(); *p; p += std::wcslen(p) + 1)
        if (std::wcsstr(p, L"VID_057E&PID_0337"))
            return true;
    return false;
#else
    return true; // Linux: as before (no such report)
#endif
}

// Before SDL's gamepad subsystem starts. Returns what it found.
inline bool SetGcAdapterHints()
{
    const bool on = GcAdapterPresent();
    SDL_SetHint(SDL_HINT_HIDAPI_LIBUSB, on ? "1" : "0");
    SDL_SetHint("SDL_HIDAPI_LIBUSB_GAMECUBE", on ? "1" : "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_GAMECUBE, "1");
    return on;
}
