// Graphics settings (<root>/settings.ini, shared by the launcher's Settings window and the in-game Settings menu):
//   gfx_backend = auto | d3d12 | vulkan | d3d11      (restart; PM_GFX_BACKEND overrides)
//   gfx_msaa    = 1 | 2 | 4 | 8                      (anti-aliasing samples, restart)
//   gfx_aniso   = 1 | 2 | 4 | 8 | 16                 (anisotropic filtering, restart)
//   gfx_vsync   = 0 | 1                              (live)
//   window_size = <w>x<h>                            (windowed size, live; the game renders at window resolution)
// Vendor-neutral: the renderer is WebGPU (Dawn) on D3D12/Vulkan/D3D11, the same on AMD, NVIDIA and Intel.
#pragma once
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

struct GfxSettings
{
    std::string backend = "auto";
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
        if (msaa != 1 && msaa != 2 && msaa != 4 && msaa != 8) msaa = 1;
        if (aniso != 1 && aniso != 2 && aniso != 4 && aniso != 8 && aniso != 16) aniso = 16;
        if (width < 640 || height < 480 || width > 7680 || height > 4320) width = 1280, height = 720;
    }
};
