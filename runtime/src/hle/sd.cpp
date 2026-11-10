// Project+ build: gfFileIO::readSDFile served from the P+ SD folder on the host (the folder that
// holds Project+/; PM_SD_DIR overrides). No SD hardware is emulated: P+ code reads its SD files
// through this game function (MultiGCT reads Project+/BOOST.GCT; its disc fallback calls into
// readFile's epilogue and only works because the SD read succeeds on console).
// gfFileIORequest: +0 path, +4 file offset, +8 size (0 = whole file; set to the bytes read),
// +12 buffer. Returns 0 on success.
#ifdef PM_PPLUS
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../memory.h"

namespace fs = std::filesystem;
extern fs::path g_root;

HLE(readSDFile__8gfFileIOFP15gfFileIORequest)
{
    uint32_t req = ctx.r3.u32;
    std::string path = (const char*)mem::Host(mem::Read32(req + 0));
    uint32_t offset = mem::Read32(req + 4), size = mem::Read32(req + 8), buf = mem::Read32(req + 12);
    if (path.rfind("sd:", 0) == 0)
        path = path.substr(3);
    while (!path.empty() && path[0] == '/')
        path = path.substr(1);

    const char* env = std::getenv("PM_SD_DIR");
    fs::path root = env ? fs::path(env) : g_root / "Project+.v3.2.1.Wii" / "Project+ v3.2.1 (Wii)";
    std::ifstream in(root / path, std::ios::binary);
    if (!in)
    {
        std::printf("File Read  (SD): Open failed (%s)\n", path.c_str());
        ctx.r3.s64 = -1;
        return;
    }
    std::vector<char> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (offset > d.size())
        offset = uint32_t(d.size());
    uint32_t n = uint32_t(d.size()) - offset;
    if (size && size < n)
        n = size;
    memcpy(mem::Host(buf), d.data() + offset, n);
    mem::Write32(req + 8, n);
    std::printf("File Read  (SD): %s (size:%u byte, adr:0x%08x)\n", path.c_str(), n, buf);
    ctx.r3.s64 = 0;
}
#endif
