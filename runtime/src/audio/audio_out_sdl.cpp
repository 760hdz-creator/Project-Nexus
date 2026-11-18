// Host audio sink over SDL3 (all platforms; SDL converts 32 kHz s16 stereo to the device format).
// PM_AUDIO_WAV=<path> also dumps everything submitted to a WAV file (headless verification).
#include "audio_out.h"
#include <cstdio>
#include <cstdlib>
#include <SDL3/SDL.h>

namespace
{
    constexpr int RATE = 32000;
    constexpr size_t MAX_QUEUED_FRAMES = RATE / 5; // 200 ms: past this the device fell behind, drop

    SDL_AudioStream* stream = nullptr;

    FILE* wav = nullptr;
    uint64_t submitted = 0, dropped = 0, underruns = 0; // underrun: the device had played everything we sent
    uint32_t wavFrames = 0;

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
        // Start with a cushion so one slow game frame does not starve the device (scheduler.cpp keeps it filled).
        static const int16_t silence[CUSHION_FRAMES * 2] = {};
        if (Cushion())
            SDL_PutAudioStreamData(stream, silence, int(sizeof(silence)));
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
        submitted += count;
        const size_t queued = QueuedFrames();
        if (stream && queued == 0)
            underruns++; // the device played everything we had: an audible gap
        if (stream && queued < MAX_QUEUED_FRAMES)
            SDL_PutAudioStreamData(stream, frames, int(count * 4));
        else
            dropped += count;
        // Always in the log (Collect logs), one line per 10 s of audio: underruns, drops and the share of non-silent
        // frames. forge #8: a game that made no sound left no trace (only underruns were logged).
        static uint64_t loggedAt = 0, loud = 0; // loud: frames in blocks with any sample above +-64
        for (size_t i = 0; i < count * 2; i++)
            if (frames[i] > 64 || frames[i] < -64) { loud += count; break; }
        if (stream && submitted - loggedAt >= RATE * 10) // no device (PM_NO_AUDIO, regress): every frame "dropped"
        {
            std::printf("[audio] at %llu s: %llu underruns, %llu frames dropped, sound in %llu%% of frames\n",
                (unsigned long long)(submitted / RATE), (unsigned long long)underruns, (unsigned long long)dropped,
                (unsigned long long)(loud * 100 / (submitted - loggedAt)));
            std::fflush(stdout);
            loggedAt = submitted, loud = 0;
        }
        static const bool log = std::getenv("PM_AUDIO_LOG") != nullptr;
        if (log && submitted % (RATE * 5) < count)
        {
            std::printf("[audio] %llu s submitted, %llu frames dropped, %llu underruns, queued %zu\n",
                (unsigned long long)(submitted / RATE), (unsigned long long)dropped, (unsigned long long)underruns, QueuedFrames());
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
