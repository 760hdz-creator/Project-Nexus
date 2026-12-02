// Audio hardware layer. AI DMA and the DSP mailbox are HLE'd; the AX ucode runs host side
// (audio/axdsp.cpp). The scheduler calls audio::RunFrame every 3 ms (one AX frame): that is the
// AI DMA interrupt, whose callback (__AXOutAiCallback) builds the next frame and mails the
// command list; we run the list immediately and then signal the DSP "resume" interrupt.
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <cstdlib>
#include "ppc_recomp_shared.h"
#include "brawl_symbols.h"
#include "../guest_call.h"
#include "../audio/axdsp.h"
#include "../audio/audio_out.h"
#include "../memory.h"

extern std::filesystem::path g_root;

namespace audio
{
    uint32_t aiDmaCallback = 0;
    uint32_t dmaStart = 0, dmaLength = 0;
    bool dmaRunning = false;

    uint32_t pendingMail = 0;   // 0xBABExxxx header waiting for its list address
    uint32_t listToRun = 0;
    bool deviceOpen = false;
    uint64_t frames = 0;
    extern bool mute;

    // Volume mixer from the launcher's Settings (<root>/settings.ini: master/music/sfx = 0..100).
    uint32_t archivePlayer = 0; // nw4r::snd::SoundArchivePlayer (sndSystem), seen in GetSoundPlayer
    int masterPct = 100, musicPct = 100, sfxPct = 100;

    // Slider percent -> Q15 gain on a cubic curve, so loudness follows the slider (50% = -18 dB, 25% = -36 dB).
    // A linear gain only drops 6 dB at 50%: most of the slider did almost nothing.
    int32_t Q15(int percent)
    {
        const double x = std::clamp(percent, 0, 100) / 100.0;
        return int32_t(x * x * x * 0x8000 + 0.5);
    }
    void ApplyMixer()
    {
        axdsp::masterGain = Q15(masterPct);
        axdsp::musicGain = Q15(musicPct);
        axdsp::sfxGain = Q15(sfxPct);
    }

    void LoadMixer()
    {
        std::ifstream f(g_root / "settings.ini");
        std::string line;
        while (std::getline(f, line))
        {
            size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            std::string k = line.substr(0, eq);
            int v = std::atoi(line.c_str() + eq + 1);
            if (k == "master") masterPct = std::clamp(v, 0, 100);
            else if (k == "music") musicPct = std::clamp(v, 0, 100);
            else if (k == "sfx") sfxPct = std::clamp(v, 0, 100);
        }
        ApplyMixer();
        std::printf("[audio] mixer master %d%% music %d%% sfx %d%%\n", masterPct, musicPct, sfxPct);
    }

    void RunFrame()
    {
        if (!dmaRunning || !aiDmaCallback)
            return;
        if (!deviceOpen)
        {
            audio_out::Init();
            LoadMixer();
            deviceOpen = true;
        }
        if (archivePlayer) // StrmBufferPool at +0xBC: { void* mBuffer; u32 mBufferSize; ... }
        {
            uint32_t buf = mem::Read32(archivePlayer + 0xBC), size = mem::Read32(archivePlayer + 0xC0);
            axdsp::strmLo = buf ? ((buf & 0x1FFFFFFF) | 0x80000000) : 0;
            axdsp::strmHi = buf ? axdsp::strmLo + size : 0;
        }
        static const bool mixLog = std::getenv("PM_MIX_LOG") != nullptr;
        if (mixLog && frames % 1000 == 0)
            std::printf("[audio] mix player %08X strm %08X-%08X voices music %u other %u\n", archivePlayer, axdsp::strmLo,
                        axdsp::strmHi, axdsp::musicVoices, axdsp::otherVoices), axdsp::musicVoices = axdsp::otherVoices = 0;
        listToRun = 0;
        GuestCall(aiDmaCallback, {}); // __AXOutAiCallback -> __AXOutNewFrame -> mails the list
        int16_t out[axdsp::FRAME_SAMPLES * 2] = {};
        if (listToRun)
        {
            axdsp::RunCommandList(listToRun, out);
            GuestCall(HLE_ADDR(__AXDSPResumeCallback), { 0 }); // DSP finished: next frame may start
        }
        if (!mute)
            audio_out::Submit(out, axdsp::FRAME_SAMPLES);
        frames++;
    }

    // Rollback frame-locked mode (net/rollback.cpp RunSoundFrame): AX frames per game frame f, a pure function of
    // f (one AX frame = 96 samples at 32 kHz = 182250 ticks, one game frame = 1013514 ticks), so every peer and
    // every re-simulation runs the same AX frames at the same point. mute: re-simulated frames make no sound.
    bool mute = false;
    uint32_t TicksForFrame(uint32_t f)
    {
        return uint32_t((uint64_t(f) + 1) * 1013514u / 182250u - uint64_t(f) * 1013514u / 182250u);
    }
}

#define HLE_RETURN(name, value) HLE(name) { ctx.r3.s64 = (value); }

HLE_RETURN(AIInit, 0)
HLE_RETURN(__AI_SRC_INIT, 0)
HLE_RETURN(__AIClockInit, 0)
HLE(AIRegisterDMACallback) { uint32_t old = audio::aiDmaCallback; audio::aiDmaCallback = ctx.r3.u32; ctx.r3.u64 = old; }
HLE(AIInitDMA) { audio::dmaStart = ctx.r3.u32; audio::dmaLength = ctx.r4.u32; }
HLE(AIStartDMA) { audio::dmaRunning = true; }
HLE(AIStopDMA) { audio::dmaRunning = false; }
HLE(AIGetDMABytesLeft) { ctx.r3.u64 = 0; }
HLE(AIGetDMAStartAddr) { ctx.r3.u64 = audio::dmaStart; }
HLE(AIGetDMALength) { ctx.r3.u64 = audio::dmaLength; }

HLE_RETURN(DSPInit, 0)
HLE_RETURN(DSPCheckInit, 1)
HLE_RETURN(DSPCheckMailToDSP, 0)
HLE_RETURN(DSPCheckMailFromDSP, 0)
HLE_RETURN(DSPReadMailFromDSP, 0)
HLE(DSPSendMailToDSP)
{
    uint32_t mail = ctx.r3.u32;
    if ((mail >> 16) == 0xBABE)
        audio::pendingMail = mail;
    else if (audio::pendingMail)
    {
        audio::listToRun = mail;
        audio::pendingMail = 0;
    }
    ctx.r3.u64 = 0;
}
HLE_RETURN(DSPAssertTask, 0)
HLE(DSPAddTask) {} // returns the task pointer (r3) unchanged
HLE_RETURN(__AXOutInitDSP, 0)

// Finds the SoundArchivePlayer for the volume mixer (read only: nothing in guest memory changes).
// SetupSoundPlayer runs once at sound init; PrepareStrmImpl on every stream start (backup).
HLE_DECLARE_ORIG(SetupSoundPlayer__Q34nw4r3snd18SoundArchivePlayerFPCQ34nw4r3snd12SoundArchivePPvPv);
HLE(SetupSoundPlayer__Q34nw4r3snd18SoundArchivePlayerFPCQ34nw4r3snd12SoundArchivePPvPv)
{
    audio::archivePlayer = ctx.r3.u32;
    HLE_ORIG(SetupSoundPlayer__Q34nw4r3snd18SoundArchivePlayerFPCQ34nw4r3snd12SoundArchivePPvPv)(ctx, base);
}
HLE_DECLARE_ORIG(PrepareStrmImpl__Q34nw4r3snd18SoundArchivePlayerFPQ44nw4r3snd6detail9StrmSoundPCQ44nw4r3snd12SoundArchive9SoundInfoPCQ44nw4r3snd12SoundArchive13StrmSoundInfoQ54nw4r3snd14SoundStartable9StartInfo15StartOffsetTypeii);
HLE(PrepareStrmImpl__Q34nw4r3snd18SoundArchivePlayerFPQ44nw4r3snd6detail9StrmSoundPCQ44nw4r3snd12SoundArchive9SoundInfoPCQ44nw4r3snd12SoundArchive13StrmSoundInfoQ54nw4r3snd14SoundStartable9StartInfo15StartOffsetTypeii)
{
    audio::archivePlayer = ctx.r3.u32;
    HLE_ORIG(PrepareStrmImpl__Q34nw4r3snd18SoundArchivePlayerFPQ44nw4r3snd6detail9StrmSoundPCQ44nw4r3snd12SoundArchive9SoundInfoPCQ44nw4r3snd12SoundArchive13StrmSoundInfoQ54nw4r3snd14SoundStartable9StartInfo15StartOffsetTypeii)(ctx, base);
}

// In-game Settings menu (settings_overlay.cpp): live volume, 0..100 like settings.ini.
namespace audio
{
    void GetMixer(int& master, int& music, int& sfx)
    {
        master = masterPct, music = musicPct, sfx = sfxPct;
    }
    void SetMixer(int master, int music, int sfx)
    {
        masterPct = std::clamp(master, 0, 100), musicPct = std::clamp(music, 0, 100), sfxPct = std::clamp(sfx, 0, 100);
        ApplyMixer();
    }
}

// Voice diagnostics (read only). Always: one "[ax] voices full" line (at most every 5 s) when nearly every AX voice
// plays or the DSP cycle budget drops voices (__AXSyncPBs pushes each with __AXPushCallbackStack; nw4r then stops
// that sound) - REX report 2026-11-14: attack sounds and music fade and stop. PM_AX_DROPLOG=1: a line every second.
namespace
{
    const bool g_dropLog = std::getenv("PM_AX_DROPLOG") != nullptr;
    uint32_t g_drops = 0, g_syncs = 0, g_peakCycles = 0, g_lastFull = 0;
}
HLE_DECLARE_ORIG(__AXPushCallbackStack);
HLE(__AXPushCallbackStack)
{
    g_drops++;
    HLE_ORIG(__AXPushCallbackStack)(ctx, base);
}
HLE_DECLARE_ORIG(__AXSyncPBs);
HLE(__AXSyncPBs)
{
    const uint32_t r13 = ctx.r13.u32;
    HLE_ORIG(__AXSyncPBs)(ctx, base);
    const uint32_t rec = mem::Read32(r13 - 14564), max = mem::Read32(r13 - 14560); // __AXRecDspCycles, __AXMaxDspCycles
    static bool once = (std::printf("[ax] max voices %u\n", mem::Read32(r13 - 14572)), true); // __AXMaxVoices
    (void)once;
    g_peakCycles = std::max(g_peakCycles, rec);
    if (++g_syncs % 333) // ~1 s of 3 ms AX frames
        return;
    const bool full = g_drops || (axdsp::walkedPeak && axdsp::runningPeak + 2 >= axdsp::walkedPeak);
    if (g_dropLog || (full && g_syncs - g_lastFull >= 333 * 5))
    {
        std::printf("[ax] %splaying %u of %u voices, dropped %u, dsp cycles %u / %u (frame %llu)\n", full ? "voices full: " : "",
                    axdsp::runningPeak, axdsp::walkedPeak, g_drops, g_peakCycles, max, (unsigned long long)audio::frames);
        std::fflush(stdout);
        if (full)
            g_lastFull = g_syncs;
    }
    g_drops = g_peakCycles = axdsp::walkedPeak = axdsp::runningPeak = 0;
}
