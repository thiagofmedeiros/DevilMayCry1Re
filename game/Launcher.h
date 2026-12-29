// Start-up dialog shown when dmc1_recomp.exe is run without arguments: pick the
// disc image, resolution, display, picture and cheat options, then play.
// Choices are remembered in dmc1_settings.ini next to the program, which the
// runtime game override (dmc1_override.cpp) reads at boot.
#pragma once
#include <cstdint>

#include <string>
#include <vector>

namespace app {

struct Resolution {
    const char* id;
    const wchar_t* label;
    int width, height;
};
extern const Resolution kResolutions[5];

struct Display {
    int x, y, width, height;
    bool primary;
};
std::vector<Display> listDisplays();

struct LaunchSettings {
    std::wstring discPath;
    int resolution = 4;      // index into kResolutions (default 4K)
    bool fullscreen = true;
    int display = 0;
    bool widescreen = true;  // 16:9 Hor+ projection
    bool gpuSharpen = false;  // contrast-adaptive sharpening of the finished picture
    bool sharpTextures = true; // textures at 4 times their resolution
    bool hdTextures = false;   // those repainted for the HD Collection (tools/hd_textures.py)
    bool smoothEdges = true;   // anti-aliasing: drawn larger than the display, then averaged
    int fog = 0;               // 0 as on the PS2, 1 half of it, 2 none
    int video = 0;           // 0 original movies, 1 SeedVR2 movies (mods/movies)
    bool infiniteHealth = false;
    int orbMultiplier = 1;   // experience: red orbs earned count this many times
};

std::wstring exeDirW();
std::wstring settingsPath();  // dmc1_settings.ini next to the program
void saveSettings(const LaunchSettings& s);
LaunchSettings loadSettings();

// Returns false when the dialog was closed without pressing Play.
bool runLauncher(LaunchSettings& settings);

// ISO9660 extraction of the disc image into dir (skips files already present with the right size).
bool extractIso(const std::wstring& iso, const std::wstring& dir, std::wstring& error);

// Unpacks the disc into game/ next to the program, unless that was done before. Refuses other discs.
bool unpackDisc(const std::wstring& iso, std::wstring& error);

// Every file on an ISO9660 image: path ("DATA/MOVIE/S0101_3.PSS"), first sector, size in bytes.
struct IsoFile { std::string path; uint32_t lba; uint32_t size; };
std::vector<IsoFile> listIsoFiles(const std::wstring& iso);

}  // namespace app
