// Broadway quantized load/store helpers (ppc_psq_load / ppc_psq_store in ppc_context.h).
// Expected values follow the Broadway user manual: dequant = value * 2^-LD_SCALE, quant = value * 2^ST_SCALE, clamped.
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "ppc_config.h"
#include "ppc_context.h"

extern "C" uint8_t g_ppcDirtyPages[0x40000] = {};

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static uint32_t gqrLoad(uint32_t type, int32_t scale) { return (type << 16) | ((uint32_t(scale) & 0x3F) << 24); }
static uint32_t gqrStore(uint32_t type, int32_t scale) { return type | ((uint32_t(scale) & 0x3F) << 8); }

int main()
{
    std::vector<uint8_t> mem(0x10000);
    uint8_t* base = mem.data();
    double p0 = 0, p1 = 0;

    // u8, scale 0
    mem[0x100] = 10; mem[0x101] = 20;
    ppc_psq_load(base, 0x100, gqrLoad(4, 0), 0, p0, p1);
    CHECK(p0 == 10.0 && p1 == 20.0);

    // u8, scale -1 (0x3F) -> * 2
    ppc_psq_load(base, 0x100, gqrLoad(4, -1), 0, p0, p1);
    CHECK(p0 == 20.0 && p1 == 40.0);

    // s8 negative
    mem[0x110] = 0xFE; mem[0x111] = 0x7F;
    ppc_psq_load(base, 0x110, gqrLoad(6, 0), 0, p0, p1);
    CHECK(p0 == -2.0 && p1 == 127.0);

    // s16 big-endian, scale 8 -> / 256
    PPC_STORE_U16(0x120, 0x0100); PPC_STORE_U16(0x122, uint16_t(int16_t(-512)));
    ppc_psq_load(base, 0x120, gqrLoad(7, 8), 0, p0, p1);
    CHECK(p0 == 1.0 && p1 == -2.0);

    // u16
    PPC_STORE_U16(0x130, 0xFFFF);
    ppc_psq_load(base, 0x130, gqrLoad(5, 0), 1, p0, p1);
    CHECK(p0 == 65535.0 && p1 == 1.0); // W=1 -> ps1 = 1.0

    // f32 pair, scale ignored
    float a = 3.5f, b = -0.25f; uint32_t ua, ub; memcpy(&ua, &a, 4); memcpy(&ub, &b, 4);
    PPC_STORE_U32(0x140, ua); PPC_STORE_U32(0x144, ub);
    ppc_psq_load(base, 0x140, gqrLoad(0, 5), 0, p0, p1);
    CHECK(p0 == 3.5 && p1 == -0.25);

    // store f32 pair
    ppc_psq_store(base, 0x150, gqrStore(0, 0), 0, 1.25, 2.5);
    { uint32_t u = PPC_LOAD_U32(0x150); float f; memcpy(&f, &u, 4); CHECK(f == 1.25f); }
    { uint32_t u = PPC_LOAD_U32(0x154); float f; memcpy(&f, &u, 4); CHECK(f == 2.5f); }

    // store u8 clamps
    ppc_psq_store(base, 0x160, gqrStore(4, 0), 0, 300.0, -5.0);
    CHECK(mem[0x160] == 255 && mem[0x161] == 0);

    // store s16 scale 4 -> * 16
    ppc_psq_store(base, 0x170, gqrStore(7, 4), 0, 1.5, -1.0);
    CHECK(int16_t(PPC_LOAD_U16(0x170)) == 24 && int16_t(PPC_LOAD_U16(0x172)) == -16);

    // W=1 store writes only one element
    mem[0x181] = 0xAA;
    ppc_psq_store(base, 0x180, gqrStore(4, 0), 1, 7.0, 9.0);
    CHECK(mem[0x180] == 7 && mem[0x181] == 0xAA);

    // s8 store clamp
    ppc_psq_store(base, 0x190, gqrStore(6, 0), 0, -200.0, 200.0);
    CHECK(int8_t(mem[0x190]) == -128 && int8_t(mem[0x191]) == 127);

    std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
