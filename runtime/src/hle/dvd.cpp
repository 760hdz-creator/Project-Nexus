// DVD: the SDK's file-system layer (DVDOpen, DVDConvertPathToEntrynum, DVDReadPrio...) runs as guest
// code; every read reaches DVDReadAbsAsyncPrio, served here from the extracted DATA partition
// (Disc/DATA/files) via the FST. Disc offsets in the SDK are word offsets (bytes >> 2).
// Project+ build: files under pf/ (PM_PF_DIR, default the P+ SD folder) replace or add to the disc
// without touching the FST (MEM1 has no room for a bigger one): DVDConvertPathToEntrynum returns a
// fake entry for a pf path, DVDFastOpen gives it a fake disc range above the real disc, reads there
// come from the pf file.
#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <cctype>
#include <string>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../file_warm.h"
#include "../guest_call.h"
#include "../memory.h"
#include "../mod_paths.h"
#include "../scheduler.h"

namespace fs = std::filesystem;
extern fs::path g_root;
int64_t PmReadsInScene(const char* scene, uint32_t visit); // pad.cpp

namespace
{
    struct DiscFile { uint64_t offset; uint32_t size; fs::path host; };
    std::vector<DiscFile> files; // sorted by disc byte offset
    bool logDvd = std::getenv("PM_DVD_LOG") != nullptr;

    uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

    void BuildFileMap()
    {
        auto data = g_root / "Disc" / "DATA";
        std::ifstream in(data / "sys" / "fst.bin", std::ios::binary);
        std::vector<uint8_t> fst((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        uint32_t count = Be32(&fst[8]);
        const char* names = (const char*)&fst[count * 12];
        // Walk entries keeping the directory stack (dir entry: next = index past its last child).
        std::vector<std::pair<uint32_t, fs::path>> dirs{ { count, data / "files" } };
        for (uint32_t i = 1; i < count; i++)
        {
            while (i >= dirs.back().first)
                dirs.pop_back();
            const uint8_t* e = &fst[i * 12];
            std::string name = names + (Be32(e) & 0xFFFFFF);
            if (e[0] == 1)
                dirs.push_back({ Be32(e + 8), dirs.back().second / name });
            else
                files.push_back({ uint64_t(Be32(e + 4)) << 2, Be32(e + 8), dirs.back().second / name });
        }
        std::sort(files.begin(), files.end(), [](auto& a, auto& b) { return a.offset < b.offset; });
        std::printf("dvd: %zu files mapped\n", files.size());
    }

#ifdef PM_PPLUS
    constexpr int32_t PF_ENTRY_BASE = 0x100000;        // fake entry numbers (real FST has ~10k)
    constexpr uint64_t PF_BYTE_BASE = 0x200000000ull;  // fake disc range: 8 GB (word offset 0x80000000)
    struct PfFile { fs::path host; uint32_t size; uint64_t offset; };
    std::vector<PfFile> pf;
    std::map<std::string, int32_t> pfByPath; // lowercase "/dir/file" -> index

    std::string Lower(std::string s)
    {
        for (auto& c : s)
            c = char(std::tolower((unsigned char)c));
        return s;
    }

    void BuildPfMap()
    {
        fs::path dir = modpaths::Pf();
        std::error_code ec;
        uint64_t off = PF_BYTE_BASE;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (!it->is_regular_file())
                continue;
            std::string rel = "/" + fs::relative(it->path(), dir).generic_string();
            uint32_t size = uint32_t(it->file_size());
            pfByPath[Lower(rel)] = int32_t(pf.size());
            pf.push_back({ it->path(), size, off });
            off += (uint64_t(size) + 0x7FFF) & ~0x7FFFull;
        }
        std::printf("dvd: %zu Project+ files from %s\n", pf.size(), dir.string().c_str());
    }

    const PfFile* PfAt(uint64_t offset)
    {
        if (offset < PF_BYTE_BASE || pf.empty())
            return nullptr;
        auto it = std::upper_bound(pf.begin(), pf.end(), offset, [](uint64_t o, const PfFile& f) { return o < f.offset; });
        return it == pf.begin() ? nullptr : &*(it - 1);
    }
#endif

    // A file that is missing, locked or cut short reads as nothing: the game goes on without that sound or model.
    void ReadFailed(const fs::path& host, uint32_t want, std::streamsize got)
    {
        static int lines = 0;
        if (got < std::streamsize(want) && lines++ < 20)
            std::fprintf(stderr, "[dvd] short read: %s gave %lld of %u bytes\n", host.filename().string().c_str(), (long long)got, want);
    }

    // The last files read stay open: the game reads a file in pieces, and each open costs a virus scanner check.
    std::ifstream& HostFile(const fs::path& host)
    {
        struct Open { const fs::path* path = nullptr; std::ifstream f; };
        static Open open[4]; // one host thread reads
        static size_t next = 0;
        for (Open& o : open)
            if (o.path == &host)
            {
                o.f.clear(); // a read past the end left it failed
                return o.f;
            }
        Open& o = open[next++ % 4];
        o.f = std::ifstream(host, std::ios::binary);
        o.path = o.f ? &host : nullptr;
        return o.f;
    }

    // Read `size` bytes at disc byte offset into guest memory. Returns bytes read.
    uint32_t DiscRead(uint64_t offset, uint32_t dst, uint32_t size)
    {
        // Test hook: PM_DVD_DELAY_MS=<n> makes every read of the first match n ms slower (a slow disk
        // or virus scanner, on one side of an online match).
        static const int delay = std::getenv("PM_DVD_DELAY_MS") ? std::atoi(std::getenv("PM_DVD_DELAY_MS")) : 0;
        if (delay > 0 && PmReadsInScene("scMelee", 1) >= 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
#ifdef PM_PPLUS
        if (const PfFile* p = PfAt(offset))
        {
            if (offset >= p->offset + p->size)
                return 0;
            std::ifstream& f = HostFile(p->host);
            f.seekg(std::streamoff(offset - p->offset));
            uint32_t n = std::min<uint32_t>(size, uint32_t(p->offset + p->size - offset));
            mem::MarkDirty(dst, uint32_t(n));
            f.read((char*)mem::Host(dst), n);
            ReadFailed(p->host, n, f.gcount());
            if (logDvd)
                std::printf("[dvd] pf %s +%llX %X -> %08X\n", p->host.filename().string().c_str(), (unsigned long long)(offset - p->offset), size, dst);
            return uint32_t(f.gcount());
        }
#endif
        auto it = std::upper_bound(files.begin(), files.end(), offset, [](uint64_t o, const DiscFile& f) { return o < f.offset; });
        if (it == files.begin())
            return 0;
        --it;
        if (offset >= it->offset + it->size)
        {
            std::fprintf(stderr, "dvd: read at %llX not inside a file\n", (unsigned long long)offset);
            return 0;
        }
        std::ifstream& f = HostFile(it->host);
        f.seekg(std::streamoff(offset - it->offset));
        uint32_t n = std::min<uint32_t>(size, uint32_t(it->offset + it->size - offset));
        mem::MarkDirty(dst, uint32_t(n));
        f.read((char*)mem::Host(dst), n);
        ReadFailed(it->host, n, f.gcount());
        if (logDvd)
            std::printf("[dvd] %s +%llX %X -> %08X\n", it->host.filename().string().c_str(), (unsigned long long)(offset - it->offset), size, dst);
        return uint32_t(f.gcount());
    }


    // What a match and the menus load, the mod's files first. Not: movies, music, trophies, padding.
    void WarmFiles()
    {
        std::vector<fs::path> list;
#ifdef PM_PPLUS
        for (const PfFile& p : pf)
            if (const std::string ext = Lower(p.host.extension().string()); ext != ".brstm" && ext != ".thp")
                list.push_back(p.host);
#endif
        const fs::path root = g_root / "Disc" / "DATA" / "files";
        for (const char* dir : { "system", "menu", "menu2", "module", "effect", "item", "fighter", "stage" })
            for (const DiscFile& f : files)
                if (const fs::path rel = f.host.lexically_relative(root); !rel.empty() && *rel.begin() == dir)
                    list.push_back(f.host);
        filewarm::Start(std::move(list));
    }

    // DVDCommandBlock fields
    constexpr uint32_t B_STATE = 0x0C, B_OFFSET = 0x10, B_LENGTH = 0x14, B_ADDR = 0x18, B_TRANSFER_TOTAL = 0x20, B_CALLBACK = 0x28;
}

HLE_DECLARE_ORIG(__DVDFSInit);

HLE(DVDInit)
{
    if (files.empty())
    {
        BuildFileMap();
#ifdef PM_PPLUS
        BuildPfMap();
#endif
        WarmFiles();
    }
    HLE_ORIG(__DVDFSInit)(ctx, base); // FST pointers from the boot info (pure RAM)
}

// DVDReadAbsAsyncPrio(DVDCommandBlock* block, void* dst, u32 size, u32 wordOffset, callback, prio)
HLE(DVDReadAbsAsyncPrio)
{
    uint32_t block = ctx.r3.u32, dst = ctx.r4.u32, size = ctx.r5.u32, off = ctx.r6.u32, cb = ctx.r7.u32;
    mem::Write32(block + B_OFFSET, off);
    mem::Write32(block + B_LENGTH, size);
    mem::Write32(block + B_ADDR, dst);
    mem::Write32(block + B_CALLBACK, cb);
    mem::Write32(block + B_STATE, 1); // busy
    uint32_t n = DiscRead(uint64_t(off) << 2, dst, size);
    sched::DeferIo([block, cb, n] {
        mem::Write32(block + B_TRANSFER_TOTAL, n);
        mem::Write32(block + B_STATE, 0); // end
        GuestCall(cb, { n, block });
    });
    ctx.r3.u64 = 1;
}

HLE(DVDGetCommandBlockStatus) { ctx.r3.s64 = int32_t(mem::Read32(ctx.r3.u32 + B_STATE)); }
HLE(DVDGetDriveStatus) { ctx.r3.s64 = 0; }
HLE(DVDSetAutoInvalidation) { ctx.r3.s64 = 1; }
HLE(DVDResume) {}
HLE(DVDCancel) { ctx.r3.s64 = 0; }
HLE(DVDCancelAsync) { ctx.r3.s64 = 1; }
HLE(DVDGetCurrentDiskID) { ctx.r3.u64 = 0x80000000; }
HLE(__DVDGetCoverStatus) { ctx.r3.s64 = 2; } // closed

HLE_DECLARE_ORIG(DVDConvertPathToEntrynum);

HLE(DVDConvertPathToEntrynum)
{
    std::string path = (const char*)mem::Host(ctx.r3.u32);
#ifdef PM_PPLUS
    {
        std::string key = Lower(path[0] == '/' ? path : "/" + path);
        auto it = pfByPath.find(key);
        // P+'s file hook sees the name before the game localizes it (common2.pac, not
        // common2_en.pac): a localized path falls back to the pf file without the suffix.
        size_t dot = key.rfind('.');
        if (it == pfByPath.end() && dot != std::string::npos && dot >= 3 && key.compare(dot - 3, 3, "_en") == 0)
            it = pfByPath.find(key.substr(0, dot - 3) + key.substr(dot));
        if (it != pfByPath.end())
        {
            ctx.r3.s64 = PF_ENTRY_BASE + it->second;
            if (logDvd)
                std::printf("[dvd] path %s -> Project+ file\n", path.c_str());
            return;
        }
    }
#endif
    HLE_ORIG(DVDConvertPathToEntrynum)(ctx, base);
    if (logDvd)
        std::printf("[dvd] path %s -> entry %d\n", path.c_str(), ctx.r3.s32);
}

#ifdef PM_PPLUS
HLE_DECLARE_ORIG(DVDFastOpen);

// DVDFastOpen(s32 entrynum, DVDFileInfo* fileInfo): fake entries describe a pf file.
HLE(DVDFastOpen)
{
    int32_t entry = ctx.r3.s32;
    if (entry >= PF_ENTRY_BASE && entry < PF_ENTRY_BASE + int32_t(pf.size()))
    {
        const PfFile& p = pf[entry - PF_ENTRY_BASE];
        uint32_t fi = ctx.r4.u32;
        mem::Write32(fi + 0x30, uint32_t(p.offset >> 2)); // start (words)
        mem::Write32(fi + 0x34, p.size);
        mem::Write32(fi + 0x38, 0);                       // callback
        mem::Write32(fi + B_STATE, 0);
        ctx.r3.u64 = 1;
        return;
    }
    HLE_ORIG(DVDFastOpen)(ctx, base);
}
#endif
