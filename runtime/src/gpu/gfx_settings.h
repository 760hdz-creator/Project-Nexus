// Graphics settings (<root>/settings.ini, shared by the launcher's Settings window and the in-game Settings menu):
//   gfx_backend = auto | d3d12 | vulkan | d3d11      (restart; PM_GFX_BACKEND overrides)
//   gfx_msaa    = 1 | 4                              (anti-aliasing samples, restart; Dawn has no 2x/8x)
//   gfx_aniso   = 1 | 2 | 4 | 8 | 16                 (anisotropic filtering, restart)
//   gfx_vsync   = 0 | 1                              (live)
//   gfx_wide    = fit | wide | stretch                (live; windows wider than 16:9: 16:9 with bars, more of the stage
//                                                     at the sides in matches, or the 16:9 picture stretched)
//   window_size = <w>x<h>                            (windowed size, live; the game renders at window resolution)
// Vendor-neutral: the renderer is WebGPU (Dawn) on D3D12/Vulkan/D3D11, the same on AMD, NVIDIA and Intel.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

struct GfxSettings
{
    std::string backend = "auto", wide = "fit";
    int msaa = 1, aniso = 16;
    bool vsync = false;
    int width = 1280, height = 720;

    void Load(const std::filesystem::path& ini)
    {
        std::ifstream f(ini);
        for (std::string line; std::getline(f, line);)
        {
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "gfx_backend") backend = v;
            else if (k == "gfx_wide") wide = v;
            else if (k == "gfx_msaa") msaa = std::atoi(v.c_str());
            else if (k == "gfx_aniso") aniso = std::atoi(v.c_str());
            else if (k == "gfx_vsync") vsync = v == "1";
            else if (k == "window_size")
            {
                const size_t x = v.find('x');
                if (x != std::string::npos)
                    width = std::atoi(v.c_str()), height = std::atoi(v.c_str() + x + 1);
            }
        }
        // Dawn (WebGPU) accepts only 1 or 4 samples on every GPU and backend; 2 or 8 abort at the first EFB
        // texture ("Multisample count (8) is not supported", exit code 5; forge issues #2, #7). Older
        // settings.ini files may still hold 2 or 8: treat any AA value as 4x.
        if (msaa != 1 && msaa != 4)
            std::fprintf(stderr, "[gfx] gfx_msaa=%d is not supported (WebGPU: off or 4x), using %s\n", msaa, msaa > 1 ? "4x" : "off");
        msaa = msaa > 1 ? 4 : 1;
        if (wide != "wide" && wide != "stretch") wide = "fit";
        if (aniso != 1 && aniso != 2 && aniso != 4 && aniso != 8 && aniso != 16) aniso = 16;
        if (width < 640 || height < 480 || width > 7680 || height > 4320) width = 1280, height = 720;
    }
};
