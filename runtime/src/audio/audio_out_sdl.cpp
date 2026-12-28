// Host audio sink over SDL3 (all platforms; SDL converts 32 kHz s16 stereo to the device format).
// PM_AUDIO_WAV=<path> also dumps everything submitted to a WAV file (headless verification).
#include "audio_out.h"
#include "axdsp.h"
#include "../memory.h"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <SDL3/SDL.h>

namespace
{
    constexpr int RATE = 32000;
    constexpr size_t MAX_QUEUED_FRAMES = RATE / 5; // 200 ms: past this the device fell behind, drop

    constexpr size_t GROW_FRAMES = RATE / 50;     // 20 ms: reserve added per underrun while playing
    constexpr size_t GROW_MAX_FRAMES = 3 * GROW_FRAMES; // 60 ms: most reserve ever added (latency cap, 100 ms total)

    SDL_AudioStream* stream = nullptr;

    FILE* wav = nullptr;
    uint64_t submitted = 0, dropped = 0;
    uint32_t wavFrames = 0;
    // Set on SDL's audio thread (OnPull). underruns: pulls the queue could not fill (SDL played silence there).
    std::atomic<uint64_t> underruns{0}, grown{0};
    std::atomic<uint64_t> lastSubmitMs{0};

    size_t TargetFrames() { return audio_out::CUSHION_FRAMES + size_t(grown.load()); }

    // Keeps the reserve at its target. Without this it only ever shrank: a hitch or an online stall used some of it
    // up, nothing put it back, and after a minute 10-25 ms were left of the 40-100 ms. Online the sound of a whole
    // game frame (17 ms) comes at once, so every small hitch then was a run of gaps ("choppy", 2026-12-28).
    // Play up to 1% slower while the reserve is low and up to 1% faster while it is high (not audible).
    // PM_AUDIO_NO_RATE=1: off (A/B tests).
    void SteerReserve(size_t queued)
    {
        static const bool off = std::getenv("PM_AUDIO_NO_RATE") != nullptr;
        if (off || !audio_out::Cushion())
            return;
        static double average = -1;
        static float set = 1.0f;
        average = average < 0 ? double(queued) : average + 0.01 * (double(queued) - average); // ~0.3 s
        const double target = double(TargetFrames());
        double err = (average - target) / target;
        err = err < -1 ? -1 : err > 1 ? 1 : err;
        const float ratio = float(1.0 + 0.01 * err);
        if (ratio - set > 0.0005f || set - ratio > 0.0005f)
            SDL_SetAudioStreamFrequencyRatio(stream, set = ratio);
    }

    void PutSilence(SDL_AudioStream* s, size_t bytes)
    {
        static const uint8_t zeros[4096] = {};
        while (bytes)
        {
            const size_t n = bytes < sizeof(zeros) ? bytes : sizeof(zeros);
            SDL_PutAudioStreamData(s, zeros, int(n));
            bytes -= n;
        }
    }

    // The device pulls a whole period (17-23 ms on the Steam Deck) at once. When a slow game frame left less than
    // that queued, SDL fills the rest with silence: the crackle of forge #8 (live capture: 6.6 gaps/s of 17-20 ms,
    // while PM_AUDIO_WAV was clean). Fill the shortfall ourselves and add 20 ms of reserve each time, so the next slow
    // frame is covered. Extra AX frames would refill it too, but the guest sound engine goes silent on those (0.1.12).
    void SDLCALL OnPull(void*, SDL_AudioStream* s, int additional, int)
    {
        if (additional <= 0 || SDL_GetTicks() - lastSubmitMs.load() > 100)
            return; // not playing (menu lock, rollback, loading): SDL plays silence; Submit primes again on resume
        underruns++;
        static const bool refill = std::getenv("PM_AUDIO_NO_REFILL") == nullptr; // A/B tests
        if (!refill)
            return;
        size_t bytes = size_t(additional + 3) & ~size_t(3);
        if (grown.load() + GROW_FRAMES <= GROW_MAX_FRAMES)
        {
            bytes += GROW_FRAMES * 4;
            grown += GROW_FRAMES;
        }
        // The queue is empty: rebuild half the reserve now (one short gap instead of a run of them); SteerReserve
        // adds the rest.
        static const bool steer = std::getenv("PM_AUDIO_NO_RATE") == nullptr;
        if (steer && bytes < TargetFrames() * 2)
            bytes = TargetFrames() * 2;
        PutSilence(s, bytes);
    }

    void WriteWavHeader()
    {
        uint32_t dataBytes = wavFrames * 4;
        struct { char riff[4]; uint32_t size; char wave[4]; char fmt[4]; uint32_t fmtSize; uint16_t format, channels;
                 uint32_t rate, byteRate; uint16_t align, bits; char data[4]; uint32_t dataSize; } h = {
            {'R','I','F','F'}, 36 + dataBytes, {'W','A','V','E'}, {'f','m','t',' '}, 16, 1, 2, RATE, RATE * 4, 4, 16,
            {'d','a','t','a'}, dataBytes };
        std::fseek(wav, 0, SEEK_SET);
        std::fwrite(&h, sizeof(h), 1, wav);
        std::fseek(wav, 0, SEEK_END);
    }
}

namespace audio_out
{
    bool Init()
    {
        if (const char* path = std::getenv("PM_AUDIO_WAV"))
        {
            wav = std::fopen(path, "wb");
            if (wav)
                WriteWavHeader();
        }
        if (std::getenv("PM_NO_AUDIO"))
            return true;
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
        {
            std::fprintf(stderr, "[audio] SDL audio init failed (%s); running silent\n", SDL_GetError());
            return false;
        }
        SDL_AudioSpec spec{ SDL_AUDIO_S16LE, 2, RATE };
        stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!stream)
        {
            std::fprintf(stderr, "[audio] SDL_OpenAudioDeviceStream failed (%s); running silent\n", SDL_GetError());
            return false;
        }
        // Start with a cushion so one slow game frame does not starve the device; OnPull rebuilds it after underruns.
        if (Cushion())
            PutSilence(stream, CUSHION_FRAMES * 4);
        SDL_SetAudioStreamGetCallback(stream, OnPull, nullptr);
        SDL_ResumeAudioStreamDevice(stream);
        SDL_AudioSpec dev{};
        int devFrames = 0;
        const SDL_AudioDeviceID id = SDL_GetAudioStreamDevice(stream);
        SDL_GetAudioDeviceFormat(id, &dev, &devFrames);
        std::printf("[audio] output: %s (driver %s, %d Hz, %d ch, %d-frame buffer)\n", SDL_GetAudioDeviceName(id),
            SDL_GetCurrentAudioDriver(), dev.freq, dev.channels, devFrames);
        std::fflush(stdout);
        return true;
    }

    void Submit(const int16_t* frames, size_t count)
    {
        if (wav)
        {
            std::fwrite(frames, 4, count, wav);
            wavFrames += uint32_t(count);
            if ((wavFrames & 0x3FFF) < count)
                WriteWavHeader(); // keep the file valid if the process is killed
        }
        static const uint64_t startMs = SDL_GetTicks(); // wall time vs audio time in the log: AX frames lost when slow
        submitted += count;
        if (stream)
            lastSubmitMs = SDL_GetTicks();
        const size_t queued = QueuedFrames();
        static size_t lowest = SIZE_MAX; // in this 10 s log line: how close the reserve came to running dry
        lowest = queued < lowest ? queued : lowest;
        if (stream)
            SteerReserve(queued);
        if (stream && queued == 0 && Cushion())
            PutSilence(stream, CUSHION_FRAMES * 4); // resuming after a pause: prime the reserve again
        if (stream && queued < MAX_QUEUED_FRAMES)
            SDL_PutAudioStreamData(stream, frames, int(count * 4));
        else
            dropped += count;
        // Always in the log (Collect logs), one line per 10 s of audio: underruns, drops and the share of non-silent
        // frames. forge #8: a game that made no sound left no trace (only underruns were logged).
        static uint32_t music0 = 0, other0 = 0;
        static uint64_t loggedAt = 0, loud = 0; // loud: frames in blocks with any sample above +-64
        for (size_t i = 0; i < count * 2; i++)
            if (frames[i] > 64 || frames[i] < -64) { loud += count; break; }
        if (stream && submitted - loggedAt >= RATE * 10) // no device (PM_NO_AUDIO, regress): every frame "dropped"
        {
            std::printf("[audio] at %llu s (wall %llu s): %llu underruns, %llu frames dropped, sound in %llu%% of frames, "
                "reserve +%llu ms, queued %zu ms (lowest %zu), voices music %.1f other %.1f\n",
                (unsigned long long)(submitted / RATE), (unsigned long long)((SDL_GetTicks() - startMs) / 1000),
                (unsigned long long)underruns.load(), (unsigned long long)dropped,
                (unsigned long long)(loud * 100 / (submitted - loggedAt)), (unsigned long long)(grown.load() * 1000 / RATE),
                QueuedFrames() * 1000 / RATE, lowest * 1000 / RATE, // average voices playing: "no music" and "no sound at all" look different
                double(axdsp::musicVoices - music0) * axdsp::FRAME_SAMPLES / double(submitted - loggedAt),
                double(axdsp::otherVoices - other0) * axdsp::FRAME_SAMPLES / double(submitted - loggedAt));
            // The game's own volumes (sndSystem, 805A01D0: setBGMVol +0x700, setEffectVol +0x70C; Options > Sound).
            if (const uint32_t snd = mem::Read32(0x805A01D0); snd >= 0x80000000 && snd < 0x94000000)
            {
                const uint32_t v[2] = { mem::Read32(snd + 0x700), mem::Read32(snd + 0x70C) };
                float f[2];
                std::memcpy(f, v, sizeof f);
                static float last[2] = { -1, -1 };
                if (f[0] != last[0] || f[1] != last[1])
                    std::printf("[audio] volume in the game: music %.2f effects %.2f\n", last[0] = f[0], last[1] = f[1]);
            }
            music0 = axdsp::musicVoices, other0 = axdsp::otherVoices;
            std::fflush(stdout);
            // Ten seconds that never came near running dry: 20 ms less reserve, so the sound does not lag behind the
            // picture after one bad moment (loading, match start). The next gap adds it back.
            if (lowest >= 2 * GROW_FRAMES && grown.load() >= GROW_FRAMES)
                grown -= GROW_FRAMES;
            loggedAt = submitted, loud = 0, lowest = SIZE_MAX;
        }
        static const bool log = std::getenv("PM_AUDIO_LOG") != nullptr;
        if (log && submitted % (RATE * 5) < count)
        {
            std::printf("[audio] %llu s submitted, %llu frames dropped, %llu underruns, queued %zu\n",
                (unsigned long long)(submitted / RATE), (unsigned long long)dropped, (unsigned long long)underruns.load(), QueuedFrames());
            std::fflush(stdout);
        }
    }

    size_t QueuedFrames()
    {
        if (!stream)
            return 0;
        int bytes = SDL_GetAudioStreamQueued(stream);
        return bytes > 0 ? size_t(bytes) / 4 : 0;
    }

    bool Open() { return stream != nullptr; }
    bool Cushion() { static const bool on = std::getenv("PM_AUDIO_NO_CUSHION") == nullptr; return on; }

    void Shutdown()
    {
        if (wav)
        {
            WriteWavHeader();
            std::fclose(wav);
            wav = nullptr;
        }
        if (stream)
        {
            SDL_DestroyAudioStream(stream);
            stream = nullptr;
        }
    }
}
