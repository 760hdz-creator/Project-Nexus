// Project+ build: the SD card's FAT layer (FA* in the Revolution VF library) served from the P+
// SD folder on the host (the folder that holds Project+/; PM_SD_DIR overrides). No SD hardware
// is emulated: everything above FA (gfFileIO::readSDFile, P+ FilePatchCode / sound streams /
// MultiGCT) runs as on console. Paths are SD-absolute ("/Project+/pf/...", optional "sd:").
//   FAFopen(path, mode) -> handle or 0 (guest struct: [[h+8]+0x264] = length)   FAFclose(h) -> 0
//   FAFstat(path, stat*) -> 0, stat+0 = size  FAFseek(h, offset, origin) -> 0
//   FAFread(buf, size, count, h) -> count     FAFwrite(buf, size, count, h) -> count
#ifdef PM_PPLUS
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    // Handles are guest structs (P+ ReplacementSoundbankEngine reads the length at [[h+8]+0x264]),
    // in the free top of the homes region: h + 0x40 is the inner object.
    constexpr uint32_t HANDLE_BASE = 0x83F00000, HANDLE_SIZE = 0x400, HANDLE_COUNT = 256;
    std::map<uint32_t, FILE*> files;
    const bool logSd = std::getenv("PM_SD_LOG") != nullptr;

    fs::path HostPath(uint32_t guestPath)
    {
        std::string p = (const char*)mem::Host(guestPath);
        if (p.rfind("sd:", 0) == 0)
            p = p.substr(3);
        else if (p.size() >= 2 && p[1] == ':') // VF drive letter ("A:/Project+/...")
            p = p.substr(2);
        while (!p.empty() && (p[0] == '/' || p[0] == '\\'))
            p = p.substr(1);
        const char* env = std::getenv("PM_SD_DIR");
        fs::path root = env ? fs::path(env) : g_root / "Project+.v3.2.1.Wii" / "Project+ v3.2.1 (Wii)";
        return root / fs::path(p).make_preferred();
    }
}

HLE(FAFopen)
{
    fs::path p = HostPath(ctx.r3.u32);
    std::string mode = (const char*)mem::Host(ctx.r4.u32);
    if (mode.find('b') == std::string::npos)
        mode += 'b';
    if (mode[0] != 'r')
        fs::create_directories(p.parent_path());
    FILE* f = _wfopen(p.wstring().c_str(), std::wstring(mode.begin(), mode.end()).c_str());
    if (logSd)
        std::printf("[sd] open %s (%s) -> %s\n", p.string().c_str(), mode.c_str(), f ? "ok" : "missing");
    if (!f)
    {
        ctx.r3.u64 = 0;
        return;
    }
    uint32_t h = 0;
    for (uint32_t i = 0; i < HANDLE_COUNT && !h; i++)
        if (!files.count(HANDLE_BASE + i * HANDLE_SIZE))
            h = HANDLE_BASE + i * HANDLE_SIZE;
    if (!h)
    {
        std::fclose(f);
        ctx.r3.u64 = 0;
        return;
    }
    std::error_code ec;
    memset(mem::Host(h), 0, HANDLE_SIZE);
    mem::Write32(h + 8, h + 0x40);
    mem::Write32(h + 0x40 + 0x264, uint32_t(fs::file_size(p, ec)));
    files[h] = f;
    ctx.r3.u64 = h;
}

HLE(FAFclose)
{
    auto it = files.find(ctx.r3.u32);
    if (it != files.end())
    {
        std::fclose(it->second);
        files.erase(it);
    }
    ctx.r3.u64 = 0;
}

HLE(FAFstat)
{
    std::error_code ec;
    fs::path p = HostPath(ctx.r3.u32);
    auto size = fs::file_size(p, ec);
    if (ec)
    {
        ctx.r3.s64 = -1;
        return;
    }
    memset(mem::Host(ctx.r4.u32), 0, 0x20);
    mem::Write32(ctx.r4.u32, uint32_t(size));
    ctx.r3.u64 = 0;
}

HLE(FAFseek)
{
    auto it = files.find(ctx.r3.u32);
    int origin = ctx.r5.s32 == 1 ? SEEK_CUR : ctx.r5.s32 == 2 ? SEEK_END : SEEK_SET;
    ctx.r3.s64 = (it != files.end() && _fseeki64(it->second, ctx.r4.s32, origin) == 0) ? 0 : -1;
}

HLE(FAFread)
{
    auto it = files.find(ctx.r6.u32);
    if (it == files.end() || !ctx.r4.u32)
    {
        ctx.r3.u64 = 0;
        return;
    }
    size_t n = std::fread(mem::Host(ctx.r3.u32), ctx.r4.u32, ctx.r5.u32, it->second);
    if (logSd)
        std::printf("[sd] read %u x %u -> %zu\n", ctx.r4.u32, ctx.r5.u32, n);
    ctx.r3.u64 = n;
}

HLE(FAFwrite)
{
    auto it = files.find(ctx.r6.u32);
    if (it == files.end() || !ctx.r4.u32)
    {
        ctx.r3.u64 = 0;
        return;
    }
    ctx.r3.u64 = std::fwrite(mem::Host(ctx.r3.u32), ctx.r4.u32, ctx.r5.u32, it->second);
}
#endif
