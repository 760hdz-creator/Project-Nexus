// DVD: the SDK's file-system layer (DVDOpen, DVDConvertPathToEntrynum, DVDReadPrio...) runs as guest
// code; every read reaches DVDReadAbsAsyncPrio, served here from the extracted DATA partition
// (Disc/DATA/files) via the FST. Disc offsets in the SDK are word offsets (bytes >> 2).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../memory.h"
#include "../scheduler.h"

namespace fs = std::filesystem;
extern fs::path g_root;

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

    // Read `size` bytes at disc byte offset into guest memory. Returns bytes read.
    uint32_t DiscRead(uint64_t offset, uint32_t dst, uint32_t size)
    {
        auto it = std::upper_bound(files.begin(), files.end(), offset, [](uint64_t o, const DiscFile& f) { return o < f.offset; });
        if (it == files.begin())
            return 0;
        --it;
        if (offset >= it->offset + it->size)
        {
            std::fprintf(stderr, "dvd: read at %llX not inside a file\n", (unsigned long long)offset);
            return 0;
        }
        std::ifstream f(it->host, std::ios::binary);
        f.seekg(std::streamoff(offset - it->offset));
        uint32_t n = std::min<uint32_t>(size, uint32_t(it->offset + it->size - offset));
        f.read((char*)mem::Host(dst), n);
        if (logDvd)
            std::printf("[dvd] %s +%llX %X -> %08X\n", it->host.filename().string().c_str(), (unsigned long long)(offset - it->offset), size, dst);
        return uint32_t(f.gcount());
    }

    // DVDCommandBlock fields
    constexpr uint32_t B_STATE = 0x0C, B_OFFSET = 0x10, B_LENGTH = 0x14, B_ADDR = 0x18, B_TRANSFER_TOTAL = 0x20, B_CALLBACK = 0x28;
}

HLE_DECLARE_ORIG(__DVDFSInit);

HLE(DVDInit)
{
    if (files.empty())
        BuildFileMap();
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
    sched::Defer([block, cb, n] {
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
    HLE_ORIG(DVDConvertPathToEntrynum)(ctx, base);
    if (logDvd)
        std::printf("[dvd] path %s -> entry %d\n", path.c_str(), ctx.r3.s32);
}
