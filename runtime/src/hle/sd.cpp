// Project+ build: the SD card's FAT layer (FA* in the Revolution VF library) served from the P+
// SD folder on the host (the folder that holds Project+/; PM_SD_DIR overrides). No SD hardware
// is emulated: everything above FA (gfFileIO::readSDFile, P+ FilePatchCode / sound streams /
// MultiGCT) runs as on console. Paths are SD-absolute ("/Project+/pf/...", optional "sd:").
//   FAFopen(path, mode) -> handle or 0 (guest struct: [[h+8]+0x264] = length)   FAFclose(h) -> 0
//   FAFstat(path, stat*) -> 0, stat+0 = size  FAFseek(h, offset, origin) -> 0
//   FAFread(buf, size, count, h) -> count     FAFwrite(buf, size, count, h) -> count
//   FAFsfirst(pattern, attr, info) / FAFsnext(info) -> 0 while an entry is found ('*' wildcards in
//   the last path part; attr 0x10 includes directories). info+557 = 8.3 name, info+570 = long name
//   (Syringe plugin scan "<mod>pf/plugins/*.rel", gfFileIO directory listing).
#ifdef PM_PPLUS
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"
#include "../mod_paths.h"

namespace fs = std::filesystem;
extern fs::path g_root;

namespace
{
    // Handles are guest structs (P+ ReplacementSoundbankEngine reads the length at [[h+8]+0x264]),
    // in the runtime scratch page (mem::SCRATCH_BASE): h + 0x40 is the inner object.
    constexpr uint32_t HANDLE_BASE = 0x84010000, HANDLE_SIZE = 0x400, HANDLE_COUNT = 256;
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
        for (auto& c : p)
            if (c == '\\')
                c = '/'; // guest separators; a backslash is not one on POSIX hosts
        return modpaths::ResolveCase(modpaths::SdRoot(), fs::path(p).make_preferred());
    }
}

#ifdef _WIN32
#define PM_FSEEK64 _fseeki64
#else
#define PM_FSEEK64 fseeko
#endif

HLE(FAFopen)
{
    fs::path p = HostPath(ctx.r3.u32);
    std::string mode = (const char*)mem::Host(ctx.r4.u32);
    if (mode.find('b') == std::string::npos)
        mode += 'b';
    if (mode[0] != 'r')
        fs::create_directories(p.parent_path());
#ifdef _WIN32
    FILE* f = _wfopen(p.wstring().c_str(), std::wstring(mode.begin(), mode.end()).c_str());
#else
    FILE* f = std::fopen(p.c_str(), mode.c_str());
#endif
    if (logSd)
        std::printf("[sd] open %s (%s) -> %s\n", p.string().c_str(), mode.c_str(), f ? "ok" : "missing");
    // PM_SD_LOG=2: guest call chain of each open (lr, then saved lr of each stack frame).
    static const bool chain = logSd && std::atoi(std::getenv("PM_SD_LOG")) >= 2;
    if (chain)
    {
        std::printf("[sd]   from %08X", uint32_t(ctx.lr));
        for (uint32_t fr = ctx.r1.u32, i = 0; i < 14 && fr >= 0x80000000u && fr < 0x81800000u; i++)
        {
            fr = PPC_LOAD_U32(fr);
            if (fr < 0x80000000u || fr >= 0x81800000u)
                break;
            std::printf(" %08X", PPC_LOAD_U32(fr + 4));
        }
        std::printf("\n");
    }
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
    ctx.r3.s64 = (it != files.end() && PM_FSEEK64(it->second, ctx.r4.s32, origin) == 0) ? 0 : -1;
}

HLE(FAFread)
{
    auto it = files.find(ctx.r6.u32);
    if (it == files.end() || !ctx.r4.u32)
    {
        ctx.r3.u64 = 0;
        return;
    }
    mem::MarkDirty(ctx.r3.u32, ctx.r4.u32 * ctx.r5.u32);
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

namespace
{
    std::map<uint32_t, std::pair<std::vector<std::string>, size_t>> finds; // info -> names, next

    bool Match(const char* pat, const char* s)
    {
        if (*pat == '*')
            return Match(pat + 1, s) || (*s && Match(pat, s + 1));
        if (!*pat)
            return !*s;
        return *s && (std::tolower((unsigned char)*pat) == std::tolower((unsigned char)*s) || *pat == '?') && Match(pat + 1, s + 1);
    }

    int32_t FindNext(uint32_t info)
    {
        auto it = finds.find(info);
        if (it == finds.end() || it->second.second >= it->second.first.size())
            return -1;
        const std::string& n = it->second.first[it->second.second++];
        memset(mem::Host(info + 557), 0, 13 + 256);
        std::string shortName = n.substr(0, 12);
        for (auto& c : shortName)
            c = char(std::toupper((unsigned char)c));
        memcpy(mem::Host(info + 557), shortName.c_str(), shortName.size());
        memcpy(mem::Host(info + 570), n.c_str(), (std::min)(n.size(), size_t(255)));
        return 0;
    }
}

HLE(FAFsfirst)
{
    std::string pattern = (const char*)mem::Host(ctx.r3.u32);
    uint32_t attr = ctx.r4.u32, info = ctx.r5.u32;
    size_t slash = pattern.find_last_of("/\\");
    std::string dir = slash == std::string::npos ? "" : pattern.substr(0, slash);
    std::string pat = pattern.substr(slash == std::string::npos ? 0 : slash + 1);
    std::vector<std::string> names;
    uint32_t dirAddr = HANDLE_BASE - 0x200; // scratch for HostPath (guest string)
    memset(mem::Host(dirAddr), 0, 0x200);
    memcpy(mem::Host(dirAddr), dir.c_str(), (std::min)(dir.size(), size_t(0x1FF)));
    std::error_code ec;
    for (auto& e : fs::directory_iterator(HostPath(dirAddr), ec))
    {
        bool isDir = e.is_directory(ec);
        if (isDir && !(attr & 0x10))
            continue;
        std::string n = e.path().filename().string();
        if (Match(pat.c_str(), n.c_str()))
            names.push_back(n);
    }
    std::sort(names.begin(), names.end());
    if (logSd)
        std::printf("[sd] sfirst %s -> %zu entries\n", pattern.c_str(), names.size());
    finds[info] = { std::move(names), 0 };
    ctx.r3.s64 = FindNext(info);
}

HLE(FAFsnext) { ctx.r3.s64 = FindNext(ctx.r3.u32); }
#endif
