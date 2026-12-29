// DevilMayCry1Re entry point.
//   dmc1_recomp.exe                 -> launcher, then play
//   dmc1_recomp.exe <SLUS_202.16>   -> boot that ELF directly (debug / scripts)
// The disc chosen in the launcher is unpacked once into game\ next to the program;
// the runtime reads the disc files from the ELF's folder.
#include "Launcher.h"
#include "ps2_runtime.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

static int bootElf(const fs::path &elf)
{
    // The game's own CD module (CDMODULE.IRX) reads raw sectors by LSN through the IOP's
    // cdvdman, so the runtime must serve them from the real disc image, not the unpacked files.
    {
        const app::LaunchSettings s = app::loadSettings();
        std::error_code ec;
        if (!s.discPath.empty() && fs::is_regular_file(s.discPath, ec))
        {
            PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
            paths.cdImage = fs::path(s.discPath);
            PS2Runtime::setIoPaths(paths);
        }
        else
        {
            std::fprintf(stderr, "[dmc1] no disc image set in dmc1_settings.ini: disc reads will fail\n");
        }
    }

    PS2Runtime runtime;
    if (!runtime.initialize("Devil May Cry"))
    {
        std::cerr << "Failed to initialize PS2 runtime" << std::endl;
        return 1;
    }
    if (!runtime.loadELF(elf.string()))
    {
        std::cerr << "Failed to load ELF: " << elf.string() << std::endl;
        return 1;
    }
    runtime.run();
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(0);
}

static void fail(const std::wstring &text)
{
    MessageBoxW(nullptr, text.c_str(), L"DevilMayCry1Re", MB_OK | MB_ICONERROR);
}

int main(int argc, char *argv[])
{
    const fs::path dir = app::exeDirW();
    std::error_code ec;
    fs::current_path(dir, ec); // shaders/, mods/ and the ini are next to the program

    try
    {
        if (argc >= 2 && argv[1] && argv[1][0])
            return bootElf(fs::absolute(argv[1]));

        app::LaunchSettings settings;
        if (!app::runLauncher(settings))
            return 0;

        const fs::path gameDir = dir / L"game";
        const fs::path elf = gameDir / L"SLUS_202.16";
        if (!fs::exists(elf, ec) || !fs::exists(gameDir / L"DATA" / L"MOVIE", ec))
        {
            std::wstring error;
            std::printf("Unpacking the disc into %s (first start only)...\n", gameDir.string().c_str());
            if (!app::extractIso(settings.discPath, gameDir.wstring(), error))
            {
                fail(L"The disc could not be unpacked:\n" + error);
                return 1;
            }
            if (!fs::exists(elf, ec))
            {
                fail(L"This is not Devil May Cry (USA) SLUS-20216: SLUS_202.16 is missing from the disc.");
                return 1;
            }
        }
        return bootElf(elf);
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
        fail(L"Fatal error, see the console window.");
    }
    return 1;
}
