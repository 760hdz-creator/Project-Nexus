// Windows audio sink over waveOut (32 kHz s16 stereo is accepted natively; the mixer resamples).
// PM_AUDIO_WAV=<path> also dumps everything submitted to a WAV file (headless verification).
#include "audio_out.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

namespace
{
    constexpr int RATE = 32000;
    constexpr int BLOCK_FRAMES = 96 * 4;  // 12 ms per waveOut buffer
    constexpr int BLOCKS = 16;           // up to 192 ms queued

    HWAVEOUT device = nullptr;
    WAVEHDR headers[BLOCKS];
    std::vector<int16_t> blocks[BLOCKS];
    int nextBlock = 0;
    std::vector<int16_t> pending; // frames not yet a full block

    FILE* wav = nullptr;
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

    void QueueBlock()
    {
        WAVEHDR& h = headers[nextBlock];
        if (!(h.dwFlags & WHDR_DONE) && h.dwFlags & WHDR_PREPARED)
        {
            // Device fell behind by a whole ring: drop this block rather than block the game.
            pending.clear();
            return;
        }
        if (h.dwFlags & WHDR_PREPARED)
            waveOutUnprepareHeader(device, &h, sizeof(h));
        blocks[nextBlock].assign(pending.begin(), pending.begin() + BLOCK_FRAMES * 2);
        pending.erase(pending.begin(), pending.begin() + BLOCK_FRAMES * 2);
        h = {};
        h.lpData = (LPSTR)blocks[nextBlock].data();
        h.dwBufferLength = BLOCK_FRAMES * 4;
        waveOutPrepareHeader(device, &h, sizeof(h));
        waveOutWrite(device, &h, sizeof(h));
        nextBlock = (nextBlock + 1) % BLOCKS;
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
        WAVEFORMATEX fmt{};
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.nChannels = 2;
        fmt.nSamplesPerSec = RATE;
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = 4;
        fmt.nAvgBytesPerSec = RATE * 4;
        if (waveOutOpen(&device, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR)
        {
            std::fprintf(stderr, "[audio] waveOutOpen failed; running silent\n");
            device = nullptr;
            return false;
        }
        for (auto& h : headers)
            h = {};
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
        if (!device)
            return;
        pending.insert(pending.end(), frames, frames + count * 2);
        while (pending.size() >= size_t(BLOCK_FRAMES * 2))
            QueueBlock();
    }

    size_t QueuedFrames()
    {
        if (!device)
            return 0;
        size_t n = pending.size() / 2;
        for (auto& h : headers)
            if ((h.dwFlags & WHDR_PREPARED) && !(h.dwFlags & WHDR_DONE))
                n += BLOCK_FRAMES;
        return n;
    }

    void Shutdown()
    {
        if (wav)
        {
            WriteWavHeader();
            std::fclose(wav);
            wav = nullptr;
        }
        if (device)
        {
            waveOutReset(device);
            for (auto& h : headers)
                if (h.dwFlags & WHDR_PREPARED)
                    waveOutUnprepareHeader(device, &h, sizeof(h));
            waveOutClose(device);
            device = nullptr;
        }
    }
}
