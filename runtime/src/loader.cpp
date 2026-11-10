// Loads the pre-linked image (assets/brawl.elf from tools/prelink.py) and sets up what the
// Wii apploader/IOS leave in low memory before jumping to __start.
#include <cstdio>
#include <fstream>
#include <vector>
#include "loader.h"
#include "memory.h"

std::vector<PristineSection> g_pristineModules;

static std::vector<uint8_t> ReadFile(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

static uint32_t Be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint16_t Be16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }

bool LoadGameImage(const std::filesystem::path& root, uint32_t& entry)
{
    auto elf = ReadFile(root / "assets" / PM_IMAGE ".elf");
    if (elf.size() < 52 || memcmp(elf.data(), "\x7F" "ELF", 4) != 0)
    {
        std::fprintf(stderr, "loader: missing assets/" PM_IMAGE ".elf (run tools/prelink.py)\n");
        return false;
    }
    entry = Be32(&elf[24]);
    uint32_t shoff = Be32(&elf[32]);
    uint16_t shnum = Be16(&elf[48]), shstrndx = Be16(&elf[50]);
    const char* shstr = (const char*)&elf[Be32(&elf[shoff + shstrndx * 40 + 16])];
    size_t loaded = 0;
    for (uint16_t i = 0; i < shnum; i++)
    {
        const uint8_t* sh = &elf[shoff + i * 40];
        uint32_t type = Be32(sh + 4), flags = Be32(sh + 8), addr = Be32(sh + 12), off = Be32(sh + 16), size = Be32(sh + 20);
        if (type != 1 || !(flags & 2)) // PROGBITS + ALLOC
            continue;
        // Project+ fixed modules ("fixed:" prefix) are homed at their console heap address: only the
        // pristine image is kept; the game loads the file there and OSLink resets it.
        bool fixedModule = strncmp(shstr + Be32(sh), "fixed:", 6) == 0;
        bool noLoad = strncmp(shstr + Be32(sh), "noload:", 7) == 0; // code-range filler (Gecko low memory)
        if (noLoad)
            continue;
        if (!fixedModule)
        {
            memcpy(mem::Host(addr), &elf[off], size);
            loaded += size;
        }
        if (fixedModule || (addr >= mem::HOMES_BASE && addr < mem::HOMES_BASE + mem::HOMES_SIZE))
            g_pristineModules.push_back({ addr, std::vector<uint8_t>(&elf[off], &elf[off] + size) });
    }
    std::printf("loader: %zu bytes from " PM_IMAGE ".elf, entry %08X\n", loaded, entry);
    return true;
}

// Low-memory globals normally written by the apploader / IOS (Wii, retail values).
bool SetupLowMemory(const std::filesystem::path& root)
{
    auto boot = ReadFile(root / "Disc" / "DATA" / "sys" / "boot.bin");
    auto fst = ReadFile(root / "Disc" / "DATA" / "sys" / "fst.bin");
    if (boot.size() < 0x440 || fst.empty())
    {
        std::fprintf(stderr, "loader: missing Disc/DATA/sys/boot.bin or fst.bin\n");
        return false;
    }

    memcpy(mem::Host(0x80000000), boot.data(), 0x20); // game ID, maker, disc number, version
    mem::Write32(0x80000020, 0x0D15EA5E);             // boot magic
    mem::Write32(0x80000024, 1);                      // version
    mem::Write32(0x80000028, mem::MEM1_SIZE);         // physical MEM1 size
    mem::Write32(0x8000002C, 0x00000023);             // console type: retail Wii (RVL)
    mem::Write32(0x800000F0, mem::MEM1_SIZE);         // simulated MEM1 size
    mem::Write32(0x800000F8, 243000000);              // bus clock
    mem::Write32(0x800000FC, 729000000);              // CPU clock

    // FST at the top of MEM1, like the apploader; arena ends below it.
    uint32_t fstAddr = (0x81800000 - uint32_t(fst.size())) & ~0x1Fu; // flush with MEM1 end: Brawl's melee heap layout needs every byte
    memcpy(mem::Host(fstAddr), fst.data(), fst.size());
    mem::Write32(0x80000038, fstAddr);
    mem::Write32(0x8000003C, uint32_t(fst.size()));
    mem::Write32(0x80000030, 0);                      // arena lo: OS computes from __ArenaLo
    mem::Write32(0x80000034, fstAddr);                // arena hi

    // Wii (MEM2 / IOS) globals at 0x80003100.
    mem::Write32(0x80003100, mem::MEM1_SIZE);
    mem::Write32(0x80003104, mem::MEM1_SIZE);
    mem::Write32(0x80003108, 0x81800000);
    // 0x80003110 = MEM1 arena end on Wii (OSInit uses it as ArenaHi): keep the FST above it.
    mem::Write32(0x80003118, mem::MEM2_SIZE);
    mem::Write32(0x8000311C, mem::MEM2_SIZE);
    // IOS36 (Brawl's IOS) leaves MEM2 up to 0x93600000: arena ends at 0x935E0000, 128 KB IPC buffer above,
    // IOS reserved 0x93600000-0x93620000 (Dolphin VersionInfo). Brawl's heap layout (and Project+) depend on it.
    mem::Write32(0x80003120, 0x93600000);             // MEM2 end
    mem::Write32(0x80003124, 0x90000800);             // usable MEM2 start
    mem::Write32(0x80003128, 0x935E0000);             // usable MEM2 end (arena hi)
    mem::Write32(0x80003130, 0x935E0000);             // IOS IPC buffer start
    mem::Write32(0x80003134, 0x93600000);             // IOS IPC buffer end
    mem::Write32(0x80003148, 0x93600000);             // IOS reserved lo
    mem::Write32(0x8000314C, 0x93620000);             // IOS reserved hi
    mem::Write32(0x80003138, 0x00000011);             // Hollywood version
    mem::Write32(0x80003140, 0x00240000);             // IOS36 (Brawl's title IOS)
    mem::Write32(0x80003188, 0x00240000);
    mem::Write32(0x80003110, fstAddr);                // MEM1 arena end (below the FST)
    memcpy(mem::Host(0x80003180), boot.data(), 4);    // game ID (Wii)
    std::printf("loader: low memory set, FST %08X (%zu bytes)\n", fstAddr, fst.size());
    return true;
}
