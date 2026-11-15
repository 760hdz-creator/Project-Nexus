// REX: the Versus submenu's CODES tile becomes an ONLINE tile (user ask 2026-11-14; A on it opens the Online
// menu, hle/pad.cpp OnlineMenuPads). REX ships no Wi-Fi tile, so the label and icon are drawn here (our own art:
// block letters and a Wi-Fi signal symbol) and written over the tile's textures once mu_menumain.pac is in
// memory; its description line is replaced the same way. Nothing on disk changes.
//   Label: TEX0 "MenMainFrMul05", 104x24 I4 (white on black). Icon: TEX0 "MenMainFrMul05_1", 64x128 I4, the left
//   half of a picture the tile model mirrors (right edge = axis). Text: "Toggle advanced codes and settings!" in
//   the menu message data (MEM2) and its display copy (MEM1); the new text has the same length.
#if defined(PM_REX)
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#include "../memory.h"

namespace
{
constexpr char kOldText[] = "Toggle advanced codes and settings!";
constexpr char kNewText[] = "Host or join an online room!       "; // same length (35)
static_assert(sizeof(kOldText) == sizeof(kNewText));

// Coverage 0..1 of a w x h picture, 4x4 supersampled; inside(x, y) in pixel units.
std::vector<float> Raster(int w, int h, const std::function<bool(float, float)>& inside)
{
    std::vector<float> c(size_t(w) * h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
        {
            int n = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++)
                    n += inside(x + (sx + 0.5f) / 4, y + (sy + 0.5f) / 4);
            c[size_t(y) * w + x] = n / 16.f;
        }
    return c;
}

// I4: 8x8 pixel blocks, two pixels per byte (high nibble first).
std::vector<uint8_t> EncodeI4(const std::vector<float>& c, int w, int h)
{
    std::vector<uint8_t> out(size_t(w) * h / 2);
    size_t p = 0;
    for (int by = 0; by < h; by += 8)
        for (int bx = 0; bx < w; bx += 8)
            for (int y = by; y < by + 8; y++)
                for (int x = bx; x < bx + 8; x += 2)
                {
                    auto v = [&](int xx) { return uint8_t(std::lround(std::clamp(c[size_t(y) * w + xx], 0.f, 1.f) * 15)); };
                    out[p++] = uint8_t(v(x) << 4 | v(x + 1));
                }
    return out;
}

// "ONLINE" in block letters: 20 px tall, 5 px strokes.
bool LabelInside(float x, float y)
{
    constexpr float top = 2, bot = 22, s = 5;
    if (y < top || y >= bot)
        return false;
    auto box = [&](float x0, float x1, float y0, float y1) { return x >= x0 && x < x1 && y >= y0 && y < y1; };
    auto O = [&](float x0) {
        const float cx = x0 + 8, cy = (top + bot) / 2, rx = 8, ry = 10;
        const float dx = (x - cx) / rx, dy = (y - cy) / ry, ix = (x - cx) / (rx - s), iy = (y - cy) / (ry - s);
        return dx * dx + dy * dy <= 1 && ix * ix + iy * iy > 1;
    };
    auto N = [&](float x0) {
        if (box(x0, x0 + s, top, bot) || box(x0 + 11, x0 + 16, top, bot))
            return true;
        const float t = (y - top) / (bot - top), mid = x0 + s * 0.5f + t * (16 - s);
        return x >= mid - s * 0.5f && x < mid + s * 0.5f && x >= x0 && x < x0 + 16;
    };
    auto L = [&](float x0) { return box(x0, x0 + s, top, bot) || box(x0, x0 + 13, bot - s, bot); };
    auto I = [&](float x0) { return box(x0, x0 + s, top, bot); };
    auto E = [&](float x0) {
        return box(x0, x0 + s, top, bot) || box(x0, x0 + 13, top, top + s) || box(x0, x0 + 11, (top + bot) / 2 - 2.5f, (top + bot) / 2 + 2.5f) ||
               box(x0, x0 + 13, bot - s, bot);
    };
    // Widths O16 N16 L13 I5 N16 E13 + 5 gaps of 3 = 94; centered in 104.
    float x0 = 5;
    if (O(x0)) return true;
    x0 += 19;
    if (N(x0)) return true;
    x0 += 19;
    if (L(x0)) return true;
    x0 += 16;
    if (I(x0)) return true;
    x0 += 8;
    if (N(x0)) return true;
    x0 += 19;
    return E(x0);
}

// Left half of a Wi-Fi signal symbol (dot + three arcs within 45 degrees of vertical); axis at x = 64.
bool IconInside(float x, float y)
{
    const float cx = 64, cy = 104, dx = x - cx, dy = y - cy;
    const float r = std::sqrt(dx * dx + dy * dy);
    if (r <= 11)
        return true;
    if (dy >= 0 || -dy < std::fabs(dx)) // above the center, within 45 degrees of vertical
        return false;
    return (r >= 24 && r <= 36) || (r >= 46 && r <= 58) || (r >= 68 && r <= 80);
}

struct State
{
    bool label = false, icon = false, text = false;
    uint32_t reads = 0;
} g;

bool TexName(const uint8_t* m, size_t size, size_t at, const char* name, int w, int h)
{
    if (at + 0x24 > size)
        return false;
    const int32_t noff = int32_t(uint32_t(m[at + 0x14]) << 24 | m[at + 0x15] << 16 | m[at + 0x16] << 8 | m[at + 0x17]);
    const int64_t na = int64_t(at) + noff;
    const size_t len = std::strlen(name) + 1;
    if (na <= 0 || size_t(na) + len > size || std::memcmp(m + na, name, len))
        return false;
    const int tw = m[at + 0x1C] << 8 | m[at + 0x1D], th = m[at + 0x1E] << 8 | m[at + 0x1F];
    const uint32_t fmt = uint32_t(m[at + 0x20]) << 24 | m[at + 0x21] << 16 | m[at + 0x22] << 8 | m[at + 0x23];
    return tw == w && th == h && fmt == 0;
}

void PatchTextures()
{
    static const std::vector<uint8_t> label = EncodeI4(Raster(104, 24, LabelInside), 104, 24);
    static const std::vector<uint8_t> icon = EncodeI4(Raster(64, 128, IconInside), 64, 128);
    const uint32_t lo = 0x90000000, hi = 0x93600000;
    uint8_t* m = mem::Host(lo);
    const size_t size = hi - lo;
    for (uint8_t* p = m; (p = static_cast<uint8_t*>(std::memchr(p, 'T', size - (p - m) - 4))) != nullptr; p++)
    {
        if (std::memcmp(p, "TEX0", 4))
            continue;
        const size_t at = p - m;
        const uint32_t doff = uint32_t(p[0x10]) << 24 | p[0x11] << 16 | p[0x12] << 8 | p[0x13];
        if (TexName(m, size, at, "MenMainFrMul05", 104, 24) && at + doff + label.size() <= size)
            std::memcpy(m + at + doff, label.data(), label.size()), g.label = true;
        else if (TexName(m, size, at, "MenMainFrMul05_1", 64, 128) && at + doff + icon.size() <= size)
            std::memcpy(m + at + doff, icon.data(), icon.size()), g.icon = true;
        if (size_t(p - m) + 5 >= size)
            break;
    }
}

void PatchText(uint32_t lo, uint32_t hi)
{
    uint8_t* m = mem::Host(lo);
    const size_t size = hi - lo, n = sizeof(kOldText) - 1;
    const auto end = m + size;
    for (uint8_t* p = m; (p = std::search(p, end, kOldText, kOldText + n)) != end; p += n)
    {
        std::memcpy(p, kNewText, n);
        g.text = true;
    }
}
} // namespace

// Each PADRead (hle/pad.cpp) with the current scene. In muMenuMain, every 30 reads until all three are written.
void RexOnlineTile(const std::string& scene)
{
    if (scene != "muMenuMain")
    {
        g = State{};
        return;
    }
    if ((g.label && g.icon && g.text) || g.reads++ % 30)
        return;
    PatchTextures();
    PatchText(0x90000000, 0x93600000); // message data
    PatchText(0x81000000, 0x81800000); // the description line's display copy
    if (g.label && g.icon && g.text)
        std::printf("[rex] Versus CODES tile -> ONLINE (label, icon, text)\n");
}
#endif
