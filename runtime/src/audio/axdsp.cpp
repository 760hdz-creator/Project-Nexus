// AX DSP ucode, host side. See axdsp.h.
//
// Per frame the list is: SETUP, ADD_TO_LR (fold last frame's surround), PROCESS (mix all PBs),
// MIX_AUXA/B/C (upload aux sends for the guest effect callbacks, mix their returns back in),
// COMPRESSOR, WM_OUTPUT (Wii Remote speaker), OUTPUT (master volume -> AI buffer), END.
#include "axdsp.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "../memory.h"

namespace
{
    using mem::Read16;
    using mem::Read32;
    using mem::Write16;
    using mem::Write32;

    constexpr int N = axdsp::FRAME_SAMPLES;

    enum Cmd : uint16_t
    {
        CMD_SETUP, CMD_ADD_TO_LR, CMD_SUB_TO_LR, CMD_ADD_SUB_TO_LR, CMD_PROCESS,
        CMD_MIX_AUXA, CMD_MIX_AUXB, CMD_MIX_AUXC, CMD_UPL_AUXA_MIX_LRSC, CMD_UPL_AUXB_MIX_LRSC,
        CMD_COMPRESSOR, CMD_OUTPUT, CMD_OUTPUT_DPL2, CMD_WM_OUTPUT, CMD_END
    };

    // Mix busses: main, aux A, aux B, aux C; each L, R, S.
    enum { BUS_MAIN, BUS_A, BUS_B, BUS_C, BUS_COUNT };
    int32_t bus[BUS_COUNT][3][N];
    // Volume mixer difference for the main bus (scaled - unscaled voice sends). Only the host's speaker copy
    // gets it: the guest's output buffers must hold the unscaled mix, they are part of the online sync state.
    int32_t mixDelta[3][N];

    // AXPB field offsets (bytes, decomp AXPB.h)
    enum : uint32_t
    {
        PB_NEXT = 0x00, PB_SRC_SELECT = 0x08, PB_MIXER_CTRL = 0x0C, PB_STATE = 0x10, PB_TYPE = 0x12,
        PB_MIX = 0x14, PB_VE = 0x6A, PB_ADDR = 0x6E, PB_ADPCM = 0x7E, PB_SRC = 0xA6, PB_ADPCM_LOOP = 0xB4,
        PB_LPF = 0xBA, PB_BIQUAD = 0xC2, PB_SIZE = 0x140,
    };

    // Any guest pointer or physical address (MEM1 0x0..., MEM2 0x1...) -> cached guest address.
    inline uint32_t Guest(uint32_t a) { return (a & 0x1FFFFFFF) | 0x80000000; }

    inline bool Readable(uint32_t g, uint32_t len)
    {
        return (g >= mem::MEM1_BASE && g + len <= mem::MEM1_BASE + mem::MEM1_SIZE) ||
               (g >= mem::MEM2_BASE && g + len <= mem::MEM2_BASE + mem::MEM2_SIZE);
    }

    inline int16_t Clamp16(int32_t v) { return int16_t(std::clamp(v, -32768, 32767)); }

    // Local copy of one PB (big-endian u16 words in guest memory).
    struct PB
    {
        uint16_t w[PB_SIZE / 2];
        uint16_t& operator[](uint32_t byteOff) { return w[byteOff / 2]; }
        uint32_t U32(uint32_t off) { return (uint32_t((*this)[off]) << 16) | (*this)[off + 2]; }
        void SetU32(uint32_t off, uint32_t v) { (*this)[off] = uint16_t(v >> 16); (*this)[off + 2] = uint16_t(v); }
    };

    struct Voice
    {
        PB& pb;
        bool stopped = false;

        // ADDR block
        uint32_t loopFlag() { return pb[PB_ADDR + 0x0]; }
        uint32_t format() { return pb[PB_ADDR + 0x2]; }

        int16_t ReadSample()
        {
            if (stopped)
                return 0;
            uint32_t cur = pb.U32(PB_ADDR + 0xC);
            int32_t s = 0;
            switch (format())
            {
            case 0: // DSP-ADPCM, nibble addresses; frame = 1 header byte + 14 nibbles
            {
                if ((cur & 0xF) == 0)
                {
                    uint32_t g = Guest(cur >> 1);
                    pb[PB_ADPCM + 0x22] = Readable(g, 1) ? mem::base[g] : 0;
                    cur += 2;
                }
                uint32_t g = Guest(cur >> 1);
                uint8_t byte = Readable(g, 1) ? mem::base[g] : 0;
                int32_t nib = (cur & 1) ? (byte & 0xF) : (byte >> 4);
                if (nib >= 8)
                    nib -= 16;
                uint16_t ps = pb[PB_ADPCM + 0x22];
                int idx = (ps >> 4) & 7;
                int32_t c1 = int16_t(pb[PB_ADPCM + idx * 4]), c2 = int16_t(pb[PB_ADPCM + idx * 4 + 2]);
                int32_t yn1 = int16_t(pb[PB_ADPCM + 0x24]), yn2 = int16_t(pb[PB_ADPCM + 0x26]);
                int32_t v = ((nib << (ps & 0xF)) << 11) + c1 * yn1 + c2 * yn2;
                s = Clamp16((v + 1024) >> 11);
                pb[PB_ADPCM + 0x26] = uint16_t(yn1);
                pb[PB_ADPCM + 0x24] = uint16_t(s);
                break;
            }
            case 10: // PCM16, sample addresses
            {
                uint32_t g = Guest(cur * 2);
                s = Readable(g, 2) ? int16_t(Read16(g)) : 0;
                break;
            }
            case 25: // PCM8, byte addresses
            {
                uint32_t g = Guest(cur);
                s = Readable(g, 1) ? int32_t(int8_t(mem::base[g])) << 8 : 0;
                break;
            }
            default:
                stopped = true;
                pb[PB_STATE] = 0;
                return 0;
            }

            uint32_t end = pb.U32(PB_ADDR + 0x8);
            if (cur == end)
            {
                if (loopFlag())
                {
                    cur = pb.U32(PB_ADDR + 0x4);
                    if (format() == 0)
                    {
                        pb[PB_ADPCM + 0x22] = pb[PB_ADPCM_LOOP + 0x0];
                        if (pb[PB_TYPE] == 0) // AX_VOICE_NORMAL; streams keep their history
                        {
                            pb[PB_ADPCM + 0x24] = pb[PB_ADPCM_LOOP + 0x2];
                            pb[PB_ADPCM + 0x26] = pb[PB_ADPCM_LOOP + 0x4];
                        }
                    }
                }
                else
                {
                    stopped = true;
                    pb[PB_STATE] = 0;
                }
            }
            else
                cur++;
            pb.SetU32(PB_ADDR + 0xC, cur);
            return int16_t(s);
        }
    };

    // Catmull-Rom between h1 and h2 at t in [0,1) (16-bit fraction).
    inline int32_t Cubic(int32_t h0, int32_t h1, int32_t h2, int32_t h3, uint32_t frac)
    {
        float t = frac / 65536.0f;
        float a = -0.5f * h0 + 1.5f * h1 - 1.5f * h2 + 0.5f * h3;
        float b = h0 - 2.5f * h1 + 2.0f * h2 - 0.5f * h3;
        float c = -0.5f * h0 + 0.5f * h2;
        return int32_t(((a * t + b) * t + c) * t + h1);
    }

    void ProcessVoice(uint32_t pbAddr)
    {
        PB pb;
        for (uint32_t i = 0; i < PB_SIZE / 2; i++)
            pb.w[i] = Read16(pbAddr + i * 2);
        if (pb[PB_STATE] != 1)
            return;

        axdsp::running++;
        Voice v{ pb };
        int16_t samples[N];
        // Mixer gain for this voice's main sends: music if it reads from the stream buffer pool.
        bool music = false;
        if (axdsp::strmHi > axdsp::strmLo)
        {
            uint32_t cur = pb.U32(PB_ADDR + 0xC), fmt = v.format();
            uint32_t g = Guest(fmt == 0 ? cur >> 1 : fmt == 0xA ? cur * 2 : cur);
            music = g >= axdsp::strmLo && g < axdsp::strmHi;
        }
        const int32_t gain = music ? axdsp::musicGain : axdsp::sfxGain;
        (music ? axdsp::musicVoices : axdsp::otherVoices)++;

        // Sample rate conversion: 16.16 ratio, 4-sample history (oldest first).
        uint32_t ratio = pb.U32(PB_SRC + 0x0);
        uint32_t frac = pb[PB_SRC + 0x4];
        int32_t h[4];
        for (int i = 0; i < 4; i++)
            h[i] = int16_t(pb[PB_SRC + 0x6 + i * 2]);
        uint16_t srcSelect = pb[PB_SRC_SELECT]; // 0 polyphase (4-tap), 1 linear, 2 none
        if (srcSelect == 2)
            ratio = 0x10000; // no SRC: one input sample per output; the ratio field is unused (THP leaves 0)
        for (int i = 0; i < N; i++)
        {
            int32_t s;
            if (srcSelect == 0) s = Cubic(h[0], h[1], h[2], h[3], frac);
            else if (srcSelect == 1) s = h[1] + int32_t((int64_t(h[2] - h[1]) * frac) >> 16);
            else s = h[1];
            samples[i] = Clamp16(s);
            frac += ratio;
            for (uint32_t n = frac >> 16; n; n--)
            {
                h[0] = h[1]; h[1] = h[2]; h[2] = h[3];
                h[3] = v.ReadSample();
            }
            frac &= 0xFFFF;
        }
        pb[PB_SRC + 0x4] = uint16_t(frac);
        for (int i = 0; i < 4; i++)
            pb[PB_SRC + 0x6 + i * 2] = uint16_t(h[i]);

        // One-pole low-pass: y = (a0*x + b0*y1) >> 15
        if (pb[PB_LPF + 0x0])
        {
            int32_t y1 = int16_t(pb[PB_LPF + 0x2]), a0 = pb[PB_LPF + 0x4], b0 = pb[PB_LPF + 0x6];
            for (int i = 0; i < N; i++)
                samples[i] = int16_t(y1 = Clamp16((a0 * samples[i] + b0 * y1) >> 15));
            pb[PB_LPF + 0x2] = uint16_t(y1);
        }
        // Biquad (coefficients 2.14)
        if (pb[PB_BIQUAD + 0x0])
        {
            int32_t x1 = int16_t(pb[PB_BIQUAD + 0x2]), x2 = int16_t(pb[PB_BIQUAD + 0x4]);
            int32_t y1 = int16_t(pb[PB_BIQUAD + 0x6]), y2 = int16_t(pb[PB_BIQUAD + 0x8]);
            int32_t b0 = int16_t(pb[PB_BIQUAD + 0xA]), b1 = int16_t(pb[PB_BIQUAD + 0xC]), b2 = int16_t(pb[PB_BIQUAD + 0xE]);
            int32_t a1 = int16_t(pb[PB_BIQUAD + 0x10]), a2 = int16_t(pb[PB_BIQUAD + 0x12]);
            for (int i = 0; i < N; i++)
            {
                int32_t x = samples[i];
                int32_t y = Clamp16((b0 * x + b1 * x1 + b2 * x2 + a1 * y1 + a2 * y2) >> 14);
                x2 = x1; x1 = x; y2 = y1; y1 = y;
                samples[i] = int16_t(y);
            }
            pb[PB_BIQUAD + 0x2] = uint16_t(x1); pb[PB_BIQUAD + 0x4] = uint16_t(x2);
            pb[PB_BIQUAD + 0x6] = uint16_t(y1); pb[PB_BIQUAD + 0x8] = uint16_t(y2);
        }

        // Volume envelope (1.15 volume, per-sample delta)
        int32_t ve = pb[PB_VE + 0x0], veDelta = int16_t(pb[PB_VE + 0x2]);
        for (int i = 0; i < N; i++)
        {
            samples[i] = Clamp16((samples[i] * ve) >> 15);
            ve = std::clamp(ve + veDelta, 0, 0xFFFF);
        }
        pb[PB_VE + 0x0] = uint16_t(ve);

        // Mixer: AXPBMIX holds (volume, delta) pairs; mixerCtrl selects sends and ramps.
        struct Send { int bus, chan; uint32_t mixOff; uint32_t enableBit, rampBit; };
        static const Send sends[] = {
            { BUS_MAIN, 0, 0x00, 1u << 0, 1u << 2 }, { BUS_MAIN, 1, 0x04, 1u << 1, 1u << 2 }, { BUS_MAIN, 2, 0x20, 1u << 3, 1u << 4 },
            { BUS_A, 0, 0x08, 1u << 16, 1u << 18 }, { BUS_A, 1, 0x0C, 1u << 17, 1u << 18 }, { BUS_A, 2, 0x24, 1u << 19, 1u << 20 },
            { BUS_B, 0, 0x10, 1u << 21, 1u << 23 }, { BUS_B, 1, 0x14, 1u << 22, 1u << 23 }, { BUS_B, 2, 0x28, 1u << 24, 1u << 25 },
            { BUS_C, 0, 0x18, 1u << 26, 1u << 28 }, { BUS_C, 1, 0x1C, 1u << 27, 1u << 28 }, { BUS_C, 2, 0x2C, 1u << 29, 1u << 30 },
        };
        uint32_t ctrl = pb.U32(PB_MIXER_CTRL);
        for (const Send& s : sends)
        {
            if (!(ctrl & s.enableBit))
                continue;
            int32_t vol = pb[PB_MIX + s.mixOff];
            int32_t delta = (ctrl & s.rampBit) ? int16_t(pb[PB_MIX + s.mixOff + 2]) : 0;
            int32_t* dst = bus[s.bus][s.chan];
            int32_t* mix = s.bus == BUS_MAIN && gain != 0x8000 ? mixDelta[s.chan] : nullptr;
            for (int i = 0; i < N; i++)
            {
                const int32_t v = (samples[i] * vol) >> 15;
                dst[i] += v; // the game's mix: never scaled
                if (mix)
                    mix[i] += ((v * gain) >> 15) - v;
                vol = std::clamp(vol + delta, 0, 0xFFFF);
            }
            pb[PB_MIX + s.mixOff] = uint16_t(vol);
        }

        // Write back everything the DSP owns (state, mix, ve, addr, adpcm, src, filters).
        for (uint32_t off = PB_STATE; off < PB_BIQUAD + 0x14; off += 2)
            Write16(pbAddr + off, pb[off]);
    }

    void ReadBus(uint32_t addr, int32_t (*dst)[N], int32_t vol)
    {
        uint32_t g = Guest(addr);
        if (!Readable(g, 3 * N * 4))
            return;
        for (int c = 0; c < 3; c++)
            for (int i = 0; i < N; i++)
                dst[c][i] += int32_t((int64_t(int32_t(Read32(g + (c * N + i) * 4))) * vol) >> 15);
    }

    void WriteBus(uint32_t addr, int32_t (*src)[N])
    {
        uint32_t g = Guest(addr);
        if (!Readable(g, 3 * N * 4))
            return;
        for (int c = 0; c < 3; c++)
            for (int i = 0; i < N; i++)
                Write32(g + (c * N + i) * 4, uint32_t(src[c][i]));
    }

    bool logCl = std::getenv("PM_AX_LOG") != nullptr;
}

namespace axdsp
{
    int32_t musicGain = 0x8000, sfxGain = 0x8000, masterGain = 0x8000;
    uint32_t strmLo = 0, strmHi = 0;
    uint32_t musicVoices = 0, otherVoices = 0;
    uint32_t running = 0, runningPeak = 0;
    uint32_t walkedPeak = 0; // most PBs in one command list since the last PM_AX_DROPLOG line (acquired voices)
}

namespace axdsp
{
    bool RunCommandList(uint32_t listAddr, int16_t* out)
    {
        uint32_t p = Guest(listAddr);
        if (!Readable(p, 128))
            return false;
        auto r16 = [&] { uint16_t v = Read16(p); p += 2; return v; };
        auto r32 = [&] { uint32_t v = Read32(p); p += 4; return v; };
        bool produced = false;
        int voices = 0;

        for (int n = 0; n < 64; n++)
        {
            uint16_t cmd = r16();
            switch (cmd)
            {
            case CMD_SETUP:
                r32(); // studio depop state; buffers simply start silent
                std::memset(bus, 0, sizeof(bus));
                std::memset(mixDelta, 0, sizeof(mixDelta));
                break;
            case CMD_ADD_TO_LR:
            case CMD_SUB_TO_LR:
            {
                // Fold last frame's surround channel into L/R (-3 dB); surround mode inverts L.
                uint32_t g = Guest(r32());
                if (!Readable(g, N * 4))
                    break;
                for (int i = 0; i < N; i++)
                {
                    int32_t s = int32_t((int64_t(int32_t(Read32(g + i * 4))) * 23170) >> 15);
                    bus[BUS_MAIN][0][i] += cmd == CMD_SUB_TO_LR ? -s : s;
                    bus[BUS_MAIN][1][i] += s;
                }
                break;
            }
            case CMD_ADD_SUB_TO_LR:
                r32(); // Dolby Pro Logic II only (SCGetSoundMode reports stereo)
                break;
            case CMD_PROCESS:
                for (uint32_t pb = r32(); pb && voices < 128; voices++)
                {
                    uint32_t g = Guest(pb);
                    static int pbLog = std::getenv("PM_AX_AUXLOG") ? 400 : 0;
                    if (pbLog > 0 && pbLog--)
                        std::printf("[ax] pb %08X\n", g);
                    if (!Readable(g, PB_SIZE))
                        break;
                    ProcessVoice(g);
                    pb = (uint32_t(Read16(g + PB_NEXT)) << 16) | Read16(g + PB_NEXT + 2);
                }
                break;
            case CMD_MIX_AUXA:
            case CMD_MIX_AUXB:
            case CMD_MIX_AUXC:
            {
                int b = BUS_A + (cmd - CMD_MIX_AUXA);
                int32_t vol = r16();
                uint32_t in = r32(), outAddr = r32();
                static int auxLog = std::getenv("PM_AX_AUXLOG") ? 64 : 0;
                if (auxLog > 0 && auxLog--)
                    std::printf("[ax] aux %c in %08X out %08X vol %d\n", 'A' + (cmd - CMD_MIX_AUXA), in, outAddr, vol);
                WriteBus(in, bus[b]);              // sends -> guest effect callback input
                ReadBus(outAddr, bus[BUS_MAIN], vol); // last frame's effect output -> main
                break;
            }
            case CMD_UPL_AUXA_MIX_LRSC:
            case CMD_UPL_AUXB_MIX_LRSC:
                r16();
                for (int i = 0; i < 6; i++) r32();
                break;
            case CMD_COMPRESSOR:
                r16(); r16(); r32(); // output is clamped instead
                break;
            case CMD_WM_OUTPUT:
                for (int i = 0; i < 4; i++) r32(); // Wii Remote speaker: silent
                break;
            case CMD_OUTPUT:
            case CMD_OUTPUT_DPL2:
            {
                int32_t vol = r16();
                uint32_t surround = Guest(r32()), lr = Guest(r32());
                static int outLog = std::getenv("PM_AX_AUXLOG") ? 16 : 0;
                if (outLog > 0 && outLog--)
                    std::printf("[ax] output surround %08X lr %08X\n", surround, lr);
                if (Readable(surround, N * 4))
                    for (int i = 0; i < N; i++)
                        Write32(surround + i * 4, uint32_t(bus[BUS_MAIN][2][i]));
                bool lrOk = Readable(lr, N * 4);
                for (int i = 0; i < N; i++)
                {
                    int16_t l = Clamp16(int32_t((int64_t(bus[BUS_MAIN][0][i]) * vol) >> 15));
                    int16_t r = Clamp16(int32_t((int64_t(bus[BUS_MAIN][1][i]) * vol) >> 15));
                    // Speakers: the mix plus the volume mixer's difference (host only).
                    out[i * 2] = Clamp16(int32_t((((int64_t(bus[BUS_MAIN][0][i] + mixDelta[0][i]) * vol) >> 15) * axdsp::masterGain) >> 15));
                    out[i * 2 + 1] = Clamp16(int32_t((((int64_t(bus[BUS_MAIN][1][i] + mixDelta[1][i]) * vol) >> 15) * axdsp::masterGain) >> 15));
                    if (lrOk)
                    {
                        Write16(lr + i * 4, uint16_t(r));
                        Write16(lr + i * 4 + 2, uint16_t(l));
                    }
                }
                produced = true;
                break;
            }
            case CMD_END:
                walkedPeak = std::max<uint32_t>(walkedPeak, voices);
                runningPeak = std::max(runningPeak, running);
                running = 0;
                if (logCl)
                    std::printf("[ax] list %08X: %d PBs walked\n", listAddr, voices);
                return produced;
            default:
                std::fprintf(stderr, "[ax] unknown command %u in list %08X\n", cmd, listAddr);
                return produced;
            }
        }
        return produced;
    }
}
