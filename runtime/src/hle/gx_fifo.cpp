// Write-gather pipe (0xCC008000) sink. The recompiler routes stores through a WGPIPE base register
// here (PPC_MM_STORE_*). Bytes are queued in guest order (big-endian) for the GX command parser.
#include <cstdint>
#include <vector>

std::vector<uint8_t> g_gxFifo;

extern "C" void PpcWgpipeWrite8(uint8_t v) { g_gxFifo.push_back(v); }
extern "C" void PpcWgpipeWrite16(uint16_t v) { g_gxFifo.push_back(uint8_t(v >> 8)); g_gxFifo.push_back(uint8_t(v)); }
extern "C" void PpcWgpipeWrite32(uint32_t v)
{
    g_gxFifo.push_back(uint8_t(v >> 24)); g_gxFifo.push_back(uint8_t(v >> 16));
    g_gxFifo.push_back(uint8_t(v >> 8)); g_gxFifo.push_back(uint8_t(v));
}

// TEMP (until the Aurora bridge consumes the FIFO): GPU work completes instantly.
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
HLE(GXDrawDone) {}
HLE(GXPixModeSync) {}
