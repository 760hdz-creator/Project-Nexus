// Project M runtime entry: map guest memory, load the pre-linked Brawl image, fill the
// function table, then run the game's own __start (_xstart) on the main guest thread.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <filesystem>
#include "ppc_recomp_shared.h"
#include "memory.h"
#include "hle/gecko.h"
#include "loader.h"
#include "game_lib.h"
#include "guest_call.h"
#include "scheduler.h"

#include "host_diag.h"

PPCContext g_mainCtx;
std::filesystem::path g_root;

// PM_RAMDUMP=<path>: MEM1 (+ <path>.mem2, <path>.home = module homes) at exit or crash (tools/syringe_rec.py diffs it against the image)
void PmDumpRam()
{
    if (const char* rd = std::getenv("PM_RAMDUMP"))
        if (FILE* f = std::fopen(rd, "wb"))
        {
            std::fwrite(mem::Host(mem::MEM1_BASE), 1, mem::MEM1_SIZE, f);
            std::fclose(f);
            if (FILE* f2 = std::fopen((std::string(rd) + ".mem2").c_str(), "wb"))
            {
                std::fwrite(mem::Host(mem::MEM2_BASE), 1, mem::MEM2_SIZE, f2);
                std::fclose(f2);
            }
            // Module homes (REX BrawlEx patches home-resident code and fills tables in its own data).
            if (FILE* f3 = std::fopen((std::string(rd) + ".home").c_str(), "wb"))
            {
                std::fwrite(mem::Host(mem::HOMES_BASE), 1, mem::HOMES_SIZE, f3);
                std::fclose(f3);
            }
        }
}

// Script token DUMP (hle/pad.cpp): MEM1 to <PM_RAMDUMP>.<n>.
void PmDumpMem1()
{
    static int n = 0;
    const char* rd = std::getenv("PM_RAMDUMP");
    if (!rd)
        return;
    const std::string path = std::string(rd) + "." + std::to_string(++n);
    if (FILE* f = std::fopen(path.c_str(), "wb"))
    {
        std::fwrite(mem::Host(mem::MEM1_BASE), 1, mem::MEM1_SIZE, f);
        std::fclose(f);
        std::printf("[dump] %s\n", path.c_str());
    }
}

static uint32_t g_watchPage = 0, g_watchAt = 0;
static void PmArmWatchAddr(uint32_t retrace);
// Called each VI retrace (scheduler) and at boot: arms PM_WATCH_PAGE.
void PmArmWatchPage(uint32_t retrace)
{
    PmArmWatchAddr(retrace);
    if (!g_watchPage || retrace != g_watchAt)
        return;
    mem::Protect(g_watchPage, 0x1000, false);
    std::printf("watching guest page %08X\n", g_watchPage);
}

// PM_WATCH_ADDR=<guest hex>[@<retrace>]: hardware write watch on one guest word (host_diag_*.cpp).
static uint32_t g_watchAddr = 0, g_watchAddrAt = 0;
static void PmArmWatchAddr(uint32_t retrace)
{
    if (g_watchAddr && retrace == g_watchAddrAt)
        host::ArmWatchAddr(g_watchAddr);
}

// PM_DUMP=<hex addr>:<words>,... prints guest words at watchdog exit (e.g. runtime code patches)
void PmDumpWords()
{
    if (const char* d = std::getenv("PM_DUMP"))
        for (const char* p = d; *p;)
        {
            char* end;
            uint32_t a = uint32_t(std::strtoul(p, &end, 16)), n = *end == ':' ? uint32_t(std::strtoul(end + 1, &end, 10)) : 8;
            for (uint32_t i = 0; i < n; i++)
                std::fprintf(stderr, "%s%08X", i % 8 ? " " : i ? "\n  " : "dump ", mem::Read32(a + i * 4));
            std::fprintf(stderr, "  (from %08X)\n", a);
            p = *end == ',' ? end + 1 : end;
            if (end == p && *p) break;
        }
}

static std::filesystem::path FindRoot(const char* argv0)
{
    // Dev layout: runtime/build/projectm.exe -> repo root two levels up; else current directory.
    auto exeDir = std::filesystem::absolute(argv0).parent_path();
    for (auto p = exeDir; !p.empty() && p != p.parent_path(); p = p.parent_path())
    {
        if (std::filesystem::exists(p / "assets" / PM_IMAGE ".elf"))
            return p;
    }
    return std::filesystem::current_path();
}

namespace session { void PreBoot(const std::filesystem::path& root); }
int main(int argc, char** argv)
{
#ifndef _WIN32
    // The launcher sends stdout/stderr to logs/<id>.log. glibc fully buffers a file stdout, so the log lagged
    // by up to 4 KB and a crash or kill lost its last lines. Line-buffer it (stderr is unbuffered already).
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
#endif
    host::InstallCrashHandlers();

    if (argc > 1 && std::strcmp(argv[1], "--list-hooks") == 0) // packaging: records/hooks_<game>.txt
    {
        game::ListHooks();
        return 0;
    }
    if (!game::Load(std::filesystem::absolute(argv[0]).parent_path()))
        return 1;
    host::SymbolsChanged();

    auto root = argc > 1 ? std::filesystem::path(argv[1]) : FindRoot(argv[0]);
    g_root = root;
    std::printf("Project Nexus runtime, root %s\n", root.string().c_str());

    const uint32_t tableSize = uint32_t(PPC_CODE_SIZE * 2);
    if (!mem::Init(tableSize))
    {
        std::fprintf(stderr, "memory map failed\n");
        return 1;
    }

    uint32_t entry = 0;
    if (!LoadGameImage(root, entry) || !SetupLowMemory(root))
        return 1;

    const size_t mapped = game::FillFunctionTable();
    gecko::Install();
    std::printf("function table: %zu entries\n", mapped);
    // PM_MISSING_FUNC=1: empty function-table slots report the call (ctr, lr) instead of jumping to 0.
    if (std::getenv("PM_MISSING_FUNC"))
    {
        for (uint64_t a = PPC_CODE_BASE; a < PPC_CODE_BASE + PPC_CODE_SIZE; a += 4)
        {
            auto& slot = PPC_LOOKUP_FUNC(mem::base, uint32_t(a));
            if (!slot)
                slot = [](PPCContext& ctx, uint8_t*) {
                    std::fprintf(stderr, "*** call to a guest address with no function: ctr=%08X lr=%08llX r12=%08X\n",
                        ctx.ctr.u32, (unsigned long long)ctx.lr, ctx.r12.u32);
                    std::abort();
                };
        }
    }

    host::StartWatchdog();

    // PM_WATCH_PAGE=<guest hex>[@<retrace>]: make that 4 KB page read-only (from VI retrace n);
    // the first guest write crashes with its location.
    if (const char* w = std::getenv("PM_WATCH_PAGE"))
    {
        g_watchPage = uint32_t(std::strtoul(w, nullptr, 16)) & ~0xFFFu;
        const char* at = std::strchr(w, '@');
        g_watchAt = at ? uint32_t(std::strtoul(at + 1, nullptr, 10)) : 0;
        if (!g_watchAt)
            PmArmWatchPage(0);
    }

    if (const char* w = std::getenv("PM_WATCH_ADDR"))
    {
        g_watchAddr = uint32_t(std::strtoul(w, nullptr, 16)) & ~3u;
        const char* at = std::strchr(w, '@');
        g_watchAddrAt = at ? uint32_t(std::strtoul(at + 1, nullptr, 10)) : 0;
        if (!g_watchAddrAt)
            PmArmWatchAddr(0);
    }

    g_mainCtx = {};
    g_mainCtx.fpscr.csr = g_mainCtx.fpscr.getcsr(); // keep host FP exceptions masked (zero csr unmasks all)
    g_currentCtx = &g_mainCtx;
    session::PreBoot(root); // room players: meet the other game and take the host's save before frame 0
    sched::InitMainThread();
    std::printf("jumping to __start %08X\n", entry);
    std::fflush(stdout);
    game::Start()(g_mainCtx, mem::base);
    std::printf("__start returned\n");
    return 0;
}
