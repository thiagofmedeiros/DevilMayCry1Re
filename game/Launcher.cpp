// Native Win32 launcher, same look as the FearEffectRe launcher:
// dark title band, white body with titled sections, grey footer.
#include "Launcher.h"
#include "movie_pack.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <filesystem>
#include <thread>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace app {

namespace fs = std::filesystem;

const Resolution kResolutions[5] = {
    {"original", L"Original (640 x 448)", 640, 448},
    {"720p", L"720p (1280 x 720)", 1280, 720},
    {"1080p", L"1080p (1920 x 1080)", 1920, 1080},
    {"1440p", L"1440p (2560 x 1440)", 2560, 1440},
    {"4k", L"4K (3840 x 2160)", 3840, 2160},
};

std::vector<Display> listDisplays() {
    std::vector<Display> out;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR mon, HDC, LPRECT, LPARAM param) -> BOOL {
            MONITORINFO info{};
            info.cbSize = sizeof info;
            if (GetMonitorInfoW(mon, &info)) {
                const RECT& r = info.rcMonitor;
                reinterpret_cast<std::vector<Display>*>(param)->push_back(
                    {r.left, r.top, r.right - r.left, r.bottom - r.top, (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    std::sort(out.begin(), out.end(), [](const Display& a, const Display& b) {
        if (a.primary != b.primary) return a.primary;
        return a.x != b.x ? a.x < b.x : a.y < b.y;
    });
    if (out.empty()) out.push_back({0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), true});
    return out;
}

std::wstring exeDirW() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return fs::path(exe).parent_path().wstring();
}

std::wstring settingsPath() {
    if (const wchar_t* other = _wgetenv(L"DMC1_SETTINGS")) // tests
        return other;
    return (fs::path(exeDirW()) / L"dmc1_settings.ini").wstring();
}

// The ini is flat "key=value" under [settings], read by the runtime override.
LaunchSettings loadSettings() {
    LaunchSettings s;
    const std::wstring ini = settingsPath();
    auto i = [&](const wchar_t* k, int d) { return static_cast<int>(GetPrivateProfileIntW(L"settings", k, d, ini.c_str())); };
    wchar_t buf[MAX_PATH];
    GetPrivateProfileStringW(L"settings", L"disc", L"", buf, MAX_PATH, ini.c_str());
    s.discPath = buf;
    s.resolution = std::clamp(i(L"resolution", s.resolution), 0, 4);
    s.fullscreen = i(L"fullscreen", s.fullscreen) != 0;
    s.display = std::max(0, i(L"display", 0));
    GetPrivateProfileStringW(L"settings", L"aspect", s.widescreen ? L"16:9" : L"4:3", buf, MAX_PATH, ini.c_str());
    s.widescreen = std::wstring(buf) == L"16:9";
    s.gpuSharpen = i(L"gpu_sharpen", s.gpuSharpen) != 0;
    s.sharpTextures = i(L"sharp_textures", s.sharpTextures) != 0;
    s.hdTextures = i(L"hd_textures", s.hdTextures) != 0;
    s.smoothEdges = i(L"smooth_edges", s.smoothEdges) != 0;
    s.fog = std::clamp(i(L"fog", i(L"clear_characters", 0) != 0 ? 1 : 0), 0, 2); // clear_characters: the older name
    s.video = i(L"upscaled_movies", s.video) != 0 ? 1 : 0;
    s.infiniteHealth = i(L"infinite_health", s.infiniteHealth) != 0;
    s.orbMultiplier = std::clamp(i(L"orb_multiplier", s.orbMultiplier), 1, 100);
    return s;
}

void saveSettings(const LaunchSettings& s) {
    const std::wstring ini = settingsPath();
    auto w = [&](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"settings", k, v.c_str(), ini.c_str()); };
    auto b = [&](const wchar_t* k, bool v) { w(k, v ? L"1" : L"0"); };
    const Resolution& r = kResolutions[std::clamp(s.resolution, 0, 4)];
    w(L"disc", s.discPath);
    w(L"resolution", std::to_wstring(s.resolution));
    w(L"width", std::to_wstring(r.width));
    w(L"height", std::to_wstring(r.height));
    w(L"aspect", s.widescreen ? L"16:9" : L"4:3");
    b(L"fullscreen", s.fullscreen);
    w(L"display", std::to_wstring(s.display));
    b(L"gpu_sharpen", s.gpuSharpen);
    b(L"sharp_textures", s.sharpTextures);
    b(L"hd_textures", s.hdTextures);
    b(L"smooth_edges", s.smoothEdges);
    w(L"fog", std::to_wstring(s.fog));
    b(L"upscaled_movies", s.video == 1);
    b(L"infinite_health", s.infiniteHealth);
    w(L"orb_multiplier", std::to_wstring(s.orbMultiplier));
}

namespace {

enum : int { kIdPath = 101, kIdBrowse, kIdResolution, kIdFullscreen, kIdPlay, kIdQuit, kIdDisplay, kIdVideo,
             kIdWidescreen, kIdSharpen, kIdHealth, kIdOrbs, kIdFog, kIdSmooth, kIdTextures, kIdHdTextures, kIdBuildMovies, kIdOpenMovies, kIdBuildTextures, kIdGetTextures, kIdGetMovies };

struct State {
    HWND path = nullptr, combo = nullptr, full = nullptr, display = nullptr, video = nullptr;
    HWND widescreen = nullptr, sharpen = nullptr, health = nullptr, orbs = nullptr, fog = nullptr, smooth = nullptr, textures = nullptr, hdTextures = nullptr;
    bool play = false, done = false;
};

constexpr int kOrbChoices[] = {1, 2, 3, 5, 10};
constexpr int kIdSection = 900, kIdHint = 950;
constexpr int kHeaderH = 72, kFooterH = 60, kClientW = 620;
constexpr COLORREF kHeaderBg = RGB(20, 18, 22), kHeaderText = RGB(240, 240, 240), kHeaderSub = RGB(150, 150, 160);
constexpr COLORREF kAccent = RGB(168, 18, 30), kHint = RGB(110, 110, 110), kBody = RGB(255, 255, 255), kFooterBg = RGB(243, 243, 243);

struct Theme {
    int dpi = 96;
    HFONT body = nullptr, section = nullptr, title = nullptr, sub = nullptr, hint = nullptr;
    HBRUSH bodyBrush = nullptr, footerBrush = nullptr, headerBrush = nullptr;
    int clientH = 0;
    int px(int v) const { return MulDiv(v, dpi, 96); }
};
Theme theme;

HFONT makeFont(int pt, int weight) {
    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(pt, theme.dpi, 72);
    lf.lfWeight = weight;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    return CreateFontIndirectW(&lf);
}

void paintLauncher(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    RECT head{0, 0, rc.right, theme.px(kHeaderH)};
    FillRect(dc, &head, theme.headerBrush);
    RECT body{0, head.bottom, rc.right, rc.bottom - theme.px(kFooterH)};
    FillRect(dc, &body, theme.bodyBrush);
    RECT foot{0, body.bottom, rc.right, rc.bottom};
    FillRect(dc, &foot, theme.footerBrush);
    RECT line{0, body.bottom, rc.right, body.bottom + 1};
    HBRUSH lineBrush = CreateSolidBrush(RGB(222, 222, 222));
    FillRect(dc, &line, lineBrush);
    DeleteObject(lineBrush);
    RECT accent{0, head.bottom - theme.px(3), rc.right, head.bottom};
    HBRUSH accentBrush = CreateSolidBrush(kAccent);
    FillRect(dc, &accent, accentBrush);
    DeleteObject(accentBrush);
    SetBkMode(dc, TRANSPARENT);
    SelectObject(dc, theme.title);
    SetTextColor(dc, kHeaderText);
    RECT t{theme.px(24), theme.px(12), rc.right, theme.px(44)};
    DrawTextW(dc, L"DEVIL MAY CRY", -1, &t, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    SelectObject(dc, theme.sub);
    SetTextColor(dc, kHeaderSub);
    RECT s{theme.px(24), theme.px(42), rc.right, theme.px(64)};
    DrawTextW(dc, L"Native PC recompilation  \x2022  plays from your own disc", -1, &s, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    EndPaint(hwnd, &ps);
}

LRESULT controlColour(HWND hwnd, HDC dc, HWND control) {
    RECT r;
    GetWindowRect(control, &r);
    POINT p{r.left, r.top};
    ScreenToClient(hwnd, &p);
    const bool footer = p.y >= theme.clientH - theme.px(kFooterH);
    const int id = GetDlgCtrlID(control);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, id == kIdSection ? kAccent : id == kIdHint ? kHint : GetSysColor(COLOR_WINDOWTEXT));
    SetBkColor(dc, footer ? kFooterBg : kBody);
    return reinterpret_cast<LRESULT>(footer ? theme.footerBrush : theme.bodyBrush);
}

std::wstring windowText(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(h, s.data(), n + 1);
    s.resize(static_cast<size_t>(n));
    return s;
}

bool startConsole(std::wstring cmd, const std::wstring& cwd) {
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, cwd.c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// SeedVR2 in ai/seedvr2 (portable, from ai/setup_seedvr2.ps1) or a venv made by hand.
bool seedvr2Installed() {
    const fs::path dir = fs::path(exeDirW()) / L"ai" / L"seedvr2";
    std::error_code ec;
    const bool python = fs::exists(dir / L"python" / L"python.exe", ec) || fs::exists(dir / L"venv" / L"Scripts" / L"python.exe", ec);
    return python && fs::exists(dir / L"repo" / L"inference_cli.py", ec) &&
           (fs::exists(dir / L"models" / L"SEEDVR2" / L"seedvr2_ema_7b_sharp-Q4_K_M.gguf", ec) ||
            fs::exists(dir / L"models" / L"SEEDVR2" / L"seedvr2_ema_3b_fp16.safetensors", ec));
}

bool offerSeedvr2Install(HWND hwnd) {
    const fs::path dir = exeDirW();
    const fs::path script = dir / L"ai" / L"setup_seedvr2.ps1";
    std::error_code ec;
    if (!fs::exists(script, ec)) {
        MessageBoxW(hwnd, L"SeedVR2 is not installed, and its installer (ai\\setup_seedvr2.ps1) is missing.", L"SeedVR2",
                    MB_OK | MB_ICONWARNING);
        return false;
    }
    if (MessageBoxW(hwnd,
                    L"Building the SeedVR2 movies needs SeedVR2. Installing it will:\n\n"
                    L"- download about 12 GB: a portable Python 3.12, PyTorch for NVIDIA graphics cards (CUDA), "
                    L"the SeedVR2 code from GitHub and the SeedVR2 7B model from Hugging Face;\n"
                    L"- put everything in the ai\\seedvr2 folder next to the game (about 16 GB on disk). "
                    L"Nothing is installed on the system; deleting that folder removes it.\n\n"
                    L"SeedVR2 needs an NVIDIA graphics card, ideally with 24 GB of video memory. "
                    L"The installation runs in a separate window.\n\nInstall SeedVR2 now?",
                    L"Install SeedVR2", MB_OKCANCEL | MB_ICONWARNING) != IDOK)
        return false;
    return startConsole(L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -Dir \"" +
                            (dir / L"ai" / L"seedvr2").wstring() + L"\"",
                        dir.wstring());
}

// Unpacks the disc if that was not done yet, while the window stays alive.
bool discReady(HWND hwnd, HWND button, const std::wstring& iso) {
    std::wstring error;
    bool good = false;
    std::thread work([&] { good = unpackDisc(iso, error); });
    const std::wstring label = windowText(button);
    SetWindowTextW(button, L"Unpacking the disc\x2026");
    EnableWindow(hwnd, FALSE);
    HANDLE handle = work.native_handle();
    while (MsgWaitForMultipleObjects(1, &handle, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    work.join();
    EnableWindow(hwnd, TRUE);
    SetForegroundWindow(hwnd);
    SetWindowTextW(button, label.c_str());
    if (!good) MessageBoxW(hwnd, (L"The disc could not be unpacked:\n" + error).c_str(), L"DevilMayCry1Re", MB_OK | MB_ICONWARNING);
    return good;
}

// ai/build_textures.ps1 installs what it needs the first time, then makes every texture that is not there yet.
void buildTextures(HWND hwnd, HWND button, const std::wstring& iso) {
    const wchar_t* title = L"Build sharper textures";
    const fs::path dir = exeDirW(), script = dir / L"ai" / L"build_textures.ps1";
    std::error_code ec;
    if (!fs::exists(script, ec) || !fs::exists(dir / L"tools" / L"make_textures.py", ec)) {
        MessageBoxW(hwnd, L"The texture builder (ai\\build_textures.ps1 and the tools folder) is missing.", title, MB_OK | MB_ICONWARNING);
        return;
    }
    const bool unpacked = fs::exists(dir / L"game" / L"SLUS_202.16", ec) && fs::exists(dir / L"game" / L"DATA" / L"MOVIE", ec);
    if (!unpacked && !fs::is_regular_file(iso, ec)) {
        MessageBoxW(hwnd, L"Choose the Devil May Cry (USA) disc image first.", title, MB_OK | MB_ICONINFORMATION);
        return;
    }
    std::wstring text = L"This redraws every texture of the game at 4 times its resolution with a large AI model, into the textures "
                        L"folder. They look better than those the game makes while you play.\n\n"
                        L"- It needs an NVIDIA graphics card. It takes about 40 minutes on an RTX 3090; slower cards take longer.\n"
                        L"- It needs about 12 GB of free memory: close the game and other large programs first.\n"
                        L"- The textures take about 4 GB on disk.\n";
    if (!fs::exists(dir / L"ai" / L"textures" / L"ready.txt", ec))
        text += L"- The first time, about 2.5 GB is downloaded: a portable Python, PyTorch and the AI model. They go into the "
                L"ai\\textures folder (about 4 GB). Nothing is installed on the system, and you can delete that folder afterwards.\n";
    if (!unpacked) text += L"- Your disc image is unpacked first (about 2.5 GB).\n";
    text += L"\nIt runs in its own window. Close that window to stop; the next time it continues where it stopped.\n\nStart now?";
    if (MessageBoxW(hwnd, text.c_str(), title, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK) return;
    if (!discReady(hwnd, button, iso)) return;
    if (!startConsole(L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -Dir \"" +
                          (dir / L"ai" / L"textures").wstring() + L"\" -Game \"" + (dir / L"game").wstring() + L"\" -Textures \"" +
                          (dir / L"textures").wstring() + L"\"",
                      dir.wstring()))
        MessageBoxW(hwnd, L"Could not start the texture builder.", title, MB_OK | MB_ICONWARNING);
}

// ai/download_textures.ps1 fetches the textures already made, for those who cannot or do not want to build them.
void downloadTextures(HWND hwnd) {
    const wchar_t* title = L"Download best textures";
    const fs::path dir = exeDirW(), script = dir / L"ai" / L"download_textures.ps1";
    std::error_code ec;
    if (!fs::exists(script, ec)) {
        MessageBoxW(hwnd, L"The texture downloader (ai\\download_textures.ps1) is missing.", title, MB_OK | MB_ICONWARNING);
        return;
    }
    if (MessageBoxW(hwnd,
                    L"This downloads every texture of the game at 4 times its resolution, already made with the large AI model, from "
                    L"Google Drive into the textures folder. The repainted HD Collection textures are included.\n\n"
                    L"- The download is 3.7 GB. Any graphics card will do.\n"
                    L"- It needs about 7.5 GB of free disk space, and half of that once it is done.\n"
                    L"- Textures you built yourself are replaced by the downloaded ones.\n\n"
                    L"It runs in its own window. Close that window to stop; the next time it continues where it stopped.\n\nStart now?",
                    title, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
        return;
    if (!startConsole(L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -Textures \"" +
                          (dir / L"textures").wstring() + L"\"",
                      dir.wstring()))
        MessageBoxW(hwnd, L"Could not start the texture downloader.", title, MB_OK | MB_ICONWARNING);
}

// ai/download_movies.ps1 fetches the 4K movies already made.
void downloadMovies(HWND hwnd) {
    const wchar_t* title = L"Download 4K movies";
    const fs::path dir = exeDirW(), script = dir / L"ai" / L"download_movies.ps1";
    std::error_code ec;
    if (!fs::exists(script, ec)) {
        MessageBoxW(hwnd, L"The movie downloader (ai\\download_movies.ps1) is missing.", title, MB_OK | MB_ICONWARNING);
        return;
    }
    if (MessageBoxW(hwnd,
                    L"This downloads the game's movies in 4K, already made with the SeedVR2 AI model, from Google Drive into "
                    L"mods\\movies\\movies.pack.\n\n"
                    L"- The download is 2.5 GB, and that much disk space must be free.\n"
                    L"- Movies you built yourself are kept in another file next to it.\n"
                    L"- With Dante's other costume, four scenes still show the original movies.\n\n"
                    L"It runs in its own window. Close that window to stop; the next time it continues where it stopped. "
                    L"When it is done, choose \"SeedVR2\" under Movies.\n\nStart now?",
                    title, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
        return;
    if (!startConsole(L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + script.wstring() + L"\" -Movies \"" +
                          (dir / L"mods" / L"movies").wstring() + L"\"",
                      dir.wstring()))
        MessageBoxW(hwnd, L"Could not start the movie downloader.", title, MB_OK | MB_ICONWARNING);
}

int movieCount() {
    std::error_code ec;
    const fs::path dir = fs::path(exeDirW()) / L"mods" / L"movies";
    const auto packed = dmc1::packedMovies(dir / L"movies.pack");
    int n = static_cast<int>(packed.size());
    for (auto& e : fs::directory_iterator(dir, ec))
        if (e.path().extension() == L".mp4" && !packed.count(e.path().stem().string())) ++n;
    return n;
}

bool haveHdTextures() {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(fs::path(exeDirW()) / L"textures_hd", ec))
        if (e.path().extension() == L".htx") return true;
    return false;
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* st = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_PAINT: paintLauncher(hwnd); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: return controlColour(hwnd, reinterpret_cast<HDC>(wp), reinterpret_cast<HWND>(lp));
        case WM_COMMAND:
            if (!st) break;
            switch (LOWORD(wp)) {
                case kIdVideo:
                    if (HIWORD(wp) == CBN_SELCHANGE && SendMessageW(st->video, CB_GETCURSEL, 0, 0) == 1 && movieCount() == 0)
                        MessageBoxW(hwnd, L"There are no SeedVR2 movies yet, so the original movies will play.\n\n"
                                          L"Press \"Download 4K movies\x2026\" to get them (2.5 GB).",
                                    L"SeedVR2 movies", MB_OK | MB_ICONINFORMATION);
                    return 0;
                case kIdHdTextures:
                    if (SendMessageW(st->hdTextures, BM_GETCHECK, 0, 0) == BST_CHECKED && !haveHdTextures()) {
                        SendMessageW(st->hdTextures, BM_SETCHECK, BST_UNCHECKED, 0);
                        MessageBoxW(hwnd, L"These textures are made from your own copy of the Devil May Cry HD Collection (Steam).\n\n"
                                          L"They have not been made yet. docs\\TECHNICAL.md explains how: tools\\hd_textures.py.\n\n"
                                          L"\"Download best textures\x2026\" already includes them, without this option.",
                                    L"HD Collection textures", MB_OK | MB_ICONINFORMATION);
                    }
                    return 0;
                case kIdBrowse: {
                    wchar_t file[MAX_PATH] = L"";
                    OPENFILENAMEW ofn{};
                    ofn.lStructSize = sizeof ofn;
                    ofn.hwndOwner = hwnd;
                    ofn.lpstrFilter = L"PS2 disc image (*.iso)\0*.iso\0All files\0*.*\0";
                    ofn.lpstrFile = file;
                    ofn.nMaxFile = MAX_PATH;
                    ofn.lpstrTitle = L"Select Devil May Cry (USA) SLUS-20216";
                    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
                    if (GetOpenFileNameW(&ofn)) SetWindowTextW(st->path, file);
                    return 0;
                }
                case kIdPlay: {
                    std::error_code ec;
                    if (!fs::is_regular_file(windowText(st->path), ec)) {
                        MessageBoxW(hwnd, L"Choose the Devil May Cry (USA) disc image first.", L"DevilMayCry1Re",
                                    MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    st->play = true;
                    st->done = true;
                    return 0;
                }
                case kIdBuildMovies: {
                    const fs::path dir = exeDirW();
                    std::error_code ec;
                    if (!fs::exists(dir / L"game" / L"DATA" / L"MOVIE", ec)) {
                        MessageBoxW(hwnd, L"Play once first, so the disc is unpacked next to the program.",
                                    L"Build SeedVR2 movies", MB_OK | MB_ICONINFORMATION);
                        return 0;
                    }
                    if (!seedvr2Installed()) {
                        offerSeedvr2Install(hwnd);
                        return 0;
                    }
                    if (MessageBoxW(hwnd,
                                    L"This enlarges the 13 movies with SeedVR2 on the graphics card (CUDA) to 4K, "
                                    L"into one file, mods\\movies\\movies.pack.\n\nIt takes about 15 hours on an RTX 3090 "
                                    L"class card, with about 14 GB of memory free on the PC. It can be stopped by closing its window and "
                                    L"resumed later (finished movies are kept).\n\nStart now?",
                                    L"Build SeedVR2 movies", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
                        return 0;
                    const fs::path aiDir = dir / L"ai" / L"seedvr2";
                    const fs::path py = fs::exists(aiDir / L"python" / L"python.exe", ec) ? aiDir / L"python" / L"python.exe"
                                                                                        : aiDir / L"venv" / L"Scripts" / L"python.exe";
                    std::wstring cmd = L"cmd.exe /k \"\"" + py.wstring() + L"\" \"" + (dir / L"tools" / L"upscale_videos.py").wstring() +
                                       L"\" --movies \"" + (dir / L"game" / L"DATA" / L"MOVIE").wstring() +
                                       L"\" --out \"" + (dir / L"mods" / L"movies").wstring() + L"\" --height 2160\"";
                    if (!startConsole(cmd, dir.wstring()))
                        MessageBoxW(hwnd, L"Could not start the movie builder.", L"Build SeedVR2 movies", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                case kIdBuildTextures:
                    buildTextures(hwnd, reinterpret_cast<HWND>(lp), windowText(st->path));
                    return 0;
                case kIdGetTextures: downloadTextures(hwnd); return 0;
                case kIdGetMovies: downloadMovies(hwnd); return 0;
                case kIdOpenMovies: {
                    const fs::path p = fs::path(exeDirW()) / L"mods" / L"movies";
                    std::error_code ec;
                    fs::create_directories(p, ec);
                    ShellExecuteW(hwnd, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    return 0;
                }
                case kIdQuit: st->done = true; return 0;
                default: break;
            }
            break;
        case WM_CLOSE:
            if (st) st->done = true;
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

bool runLauncher(LaunchSettings& settings) {
    settings = loadSettings();
    std::vector<Display> displays = listDisplays();
    if (settings.display >= static_cast<int>(displays.size())) settings.display = 0;
    const bool multiDisplay = displays.size() > 1;

    HINSTANCE inst = GetModuleHandleW(nullptr);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    {
        HDC screen = GetDC(nullptr);
        theme.dpi = GetDeviceCaps(screen, LOGPIXELSY);
        ReleaseDC(nullptr, screen);
    }
    theme.body = makeFont(9, FW_NORMAL);
    theme.section = makeFont(9, FW_SEMIBOLD);
    theme.title = makeFont(17, FW_BOLD);
    theme.sub = makeFont(9, FW_NORMAL);
    theme.hint = makeFont(8, FW_NORMAL);
    theme.bodyBrush = CreateSolidBrush(kBody);
    theme.footerBrush = CreateSolidBrush(kFooterBg);
    theme.headerBrush = CreateSolidBrush(kHeaderBg);

    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"DevilMayCry1ReLauncher";
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    RegisterClassW(&wc);

    const int L = 24, colW = 272, R = L + colW + 28, top = kHeaderH + 16;
    const int leftBottom = top + 56 + 8 + 26 + 34 + (multiDisplay ? 32 : 0) + 34 + 34 + 26 + 40 + 42 + 26 + 32 + 8;
    const int rightBottom = top + 56 + 8 + 26 + 34 + 26 + 26 + 26 + 26 + 26 + 30 + 34 + 26 + 30 + 26 + 8;
    const int bodyBottom = std::max(leftBottom, rightBottom) + 16;
    const int clientH = bodyBottom + kFooterH;

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, theme.px(kClientW), theme.px(clientH)};
    AdjustWindowRect(&r, style, FALSE);
    const int w = r.right - r.left, h = r.bottom - r.top;
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"DevilMayCry1Re", style, (GetSystemMetrics(SM_CXSCREEN) - w) / 2,
                              (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
    if (!hwnd) return false;
    {
        RECT cr;
        GetClientRect(hwnd, &cr);
        theme.clientH = cr.bottom;
    }

    State st;
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    HWND tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
                                CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd, nullptr, inst, nullptr);
    SendMessageW(tips, TTM_SETMAXTIPWIDTH, 0, theme.px(360));
    auto tip = [&](HWND c, const wchar_t* text) {
        TOOLINFOW ti{};
        ti.cbSize = sizeof ti;
        ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        ti.hwnd = hwnd;
        ti.uId = reinterpret_cast<UINT_PTR>(c);
        ti.lpszText = const_cast<wchar_t*>(text);
        SendMessageW(tips, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
    };
    auto make = [&](const wchar_t* cls, const wchar_t* text, DWORD extra, int x, int y, int cw, int ch, int id,
                    HFONT font = nullptr) {
        HWND c = CreateWindowW(cls, text, WS_CHILD | WS_VISIBLE | extra, theme.px(x), theme.px(y), theme.px(cw), theme.px(ch),
                               hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
        SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : theme.body), TRUE);
        return c;
    };
    auto section = [&](const wchar_t* text, int x, int y) { make(L"STATIC", text, 0, x, y, colW, 18, kIdSection, theme.section); };
    auto check = [&](HWND c, bool on) { SendMessageW(c, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); };

    section(L"GAME DISC", L, top);
    st.path = make(L"EDIT", settings.discPath.c_str(), WS_TABSTOP | ES_AUTOHSCROLL, L, top + 22, kClientW - 2 * L - 104, 26, kIdPath);
    SetWindowLongPtrW(st.path, GWL_EXSTYLE, GetWindowLongPtrW(st.path, GWL_EXSTYLE) | WS_EX_CLIENTEDGE);
    SetWindowPos(st.path, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    SendMessageW(st.path, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Devil May Cry (USA) SLUS-20216 .iso"));
    make(L"BUTTON", L"Browse\x2026", WS_TABSTOP, kClientW - L - 96, top + 21, 96, 28, kIdBrowse);

    // left column: display
    int y = top + 56 + 8;
    section(L"DISPLAY", L, y);
    y += 26;
    make(L"STATIC", L"Resolution", SS_CENTERIMAGE, L, y, 76, 26, 0);
    st.combo = make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, L + 80, y, colW - 80, 200, kIdResolution);
    for (const auto& item : kResolutions) SendMessageW(st.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.label));
    SendMessageW(st.combo, CB_SETCURSEL, static_cast<WPARAM>(settings.resolution), 0);
    if (multiDisplay) {
        y += 32;
        make(L"STATIC", L"Monitor", SS_CENTERIMAGE, L, y, 76, 26, 0);
        st.display = make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, L + 80, y, colW - 80, 200, kIdDisplay);
        for (size_t i = 0; i < displays.size(); ++i) {
            std::wstring label = L"Display " + std::to_wstring(i + 1) + L"  (" + std::to_wstring(displays[i].width) + L" \x00D7 " +
                                 std::to_wstring(displays[i].height) + (displays[i].primary ? L", main)" : L")");
            SendMessageW(st.display, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        }
        SendMessageW(st.display, CB_SETCURSEL, static_cast<WPARAM>(settings.display), 0);
    }
    y += 34;
    st.full = make(L"BUTTON", L"Fullscreen", WS_TABSTOP | BS_AUTOCHECKBOX, L, y, colW, 22, kIdFullscreen);
    check(st.full, settings.fullscreen);
    y += 34;
    section(L"SHARPER TEXTURES", L, y);
    y += 26;
    HWND getTex = make(L"BUTTON", L"Download best textures\x2026", WS_TABSTOP, L, y, 170, 32, kIdGetTextures);
    tip(getTex, L"Downloads every texture already made with the large AI model, with the repainted HD Collection ones (3.7 GB). "
                L"Works with any graphics card; it can be stopped and resumed.");
    y += 40;
    HWND buildTex = make(L"BUTTON", L"Build sharper textures\x2026", WS_TABSTOP, L, y, 170, 32, kIdBuildTextures);
    tip(buildTex, L"Makes every texture ahead of time with a large AI model, better than while you play. Needs an NVIDIA graphics "
                  L"card; it can be stopped and resumed.");
    y += 42;
    section(L"4K MOVIES", L, y);
    y += 26;
    HWND getMovies = make(L"BUTTON", L"Download 4K movies\x2026", WS_TABSTOP, L, y, 170, 32, kIdGetMovies);
    tip(getMovies, L"Downloads the movies already enlarged with SeedVR2 (2.5 GB); it can be stopped and resumed. "
                   L"Then choose \"SeedVR2\" under Movies.");

    // right column: picture, cheats
    y = top + 56 + 8;
    section(L"PICTURE", R, y);
    y += 26;
    make(L"STATIC", L"Movies", SS_CENTERIMAGE, R, y, 76, 26, 0);
    st.video = make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, R + 80, y, colW - 80, 200, kIdVideo);
    for (const wchar_t* label : {L"Original", L"SeedVR2 \x2013 AI 4K"})
        SendMessageW(st.video, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    SendMessageW(st.video, CB_SETCURSEL, static_cast<WPARAM>(settings.video), 0);
    tip(st.video, L"Original: the disc's movies.\nSeedVR2: movies enlarged to 4K by the SeedVR2 AI model, decoded on the "
                  L"graphics card. Get them first with \"Download 4K movies\x2026\".");
    y += 34;
    st.widescreen = make(L"BUTTON", L"Widescreen (16:9)", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdWidescreen);
    check(st.widescreen, settings.widescreen);
    tip(st.widescreen, L"Shows more of the scene to the sides instead of stretching the 4:3 picture.");
    y += 26;
    st.smooth = make(L"BUTTON", L"Smooth edges (anti-aliasing)", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdSmooth);
    check(st.smooth, settings.smoothEdges);
    tip(st.smooth, L"Draws the game larger than your display and averages it, so slanted edges have no steps.\n"
                   L"Turn it off if your graphics card cannot keep 60 frames per second.");
    y += 26;
    st.sharpen = make(L"BUTTON", L"Sharpen the picture", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdSharpen);
    check(st.sharpen, settings.gpuSharpen);
    tip(st.sharpen, L"A little more contrast in fine detail, on the graphics card. Movies are left as they are.");
    y += 26;
    st.textures = make(L"BUTTON", L"Sharper textures and health bar", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdTextures);
    check(st.textures, settings.sharpTextures);
    tip(st.textures, L"Shows every texture at 4 times its resolution: those you downloaded or built, and the "
                     L"rest redrawn by the graphics card while you play.\nOff: the textures of the PS2 game.");
    y += 26;
    st.hdTextures = make(L"BUTTON", L"Use repainted HD Collection textures", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdHdTextures);
    check(st.hdTextures, settings.hdTextures);
    tip(st.hdTextures, L"The textures Capcom repainted for the HD Collection, such as Dante's clothes and his office, "
                       L"in the PS2 game's colours. Needs \"Sharper textures\", and your own HD Collection to make them.");
    y += 26;
    make(L"STATIC", L"Fog", SS_CENTERIMAGE, R, y, 76, 26, 0);
    st.fog = make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, R + 80, y, colW - 80, 200, kIdFog);
    for (const wchar_t* label : {L"Original", L"Less", L"None"})
        SendMessageW(st.fog, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    SendMessageW(st.fog, CB_SETCURSEL, static_cast<WPARAM>(settings.fog), 0);
    tip(st.fog, L"Original: the haze of the PS2 game.\nLess: half of it; clearer enemies in dark rooms.\n"
                L"None: the deepest blacks, as in Dante's office in the HD Collection.");
    y += 34;
    section(L"CHEATS", R, y);
    y += 26;
    st.health = make(L"BUTTON", L"Infinite health", WS_TABSTOP | BS_AUTOCHECKBOX, R, y, colW, 22, kIdHealth);
    check(st.health, settings.infiniteHealth);
    tip(st.health, L"Enemy attacks no longer reduce Dante's vitality.");
    y += 30;
    make(L"STATIC", L"Experience (red orbs)", SS_CENTERIMAGE, R, y, 140, 26, 0);
    st.orbs = make(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, R + 144, y, colW - 144, 200, kIdOrbs);
    for (int n : kOrbChoices) {
        const std::wstring label = L"\x00D7 " + std::to_wstring(n) + (n == 1 ? L" (normal)" : L"");
        SendMessageW(st.orbs, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (settings.orbMultiplier >= n) SendMessageW(st.orbs, CB_SETCURSEL, SendMessageW(st.orbs, CB_GETCOUNT, 0, 0) - 1, 0);
    }
    tip(st.orbs, L"Every red orb earned, and the bonus at the end of a mission, counts this many times.\n"
                 L"Mission ranks still use the number of orbs really collected.");

    // footer
    const int fy = bodyBottom + (kFooterH - 32) / 2;
    HWND build = make(L"BUTTON", L"Build SeedVR2 movies\x2026", WS_TABSTOP, L, fy, 170, 32, kIdBuildMovies);
    tip(build, L"Enlarges every movie with SeedVR2 on the graphics card ahead of time (hours; it can be stopped and resumed).");
    make(L"BUTTON", L"Movies folder", WS_TABSTOP, L + 178, fy, 110, 32, kIdOpenMovies);
    make(L"BUTTON", L"Quit", WS_TABSTOP, kClientW - L - 100 - 8 - 120, fy, 100, 32, kIdQuit);
    HWND play = make(L"BUTTON", L"Play", WS_TABSTOP | BS_DEFPUSHBUTTON, kClientW - L - 120, fy, 120, 32, kIdPlay, theme.section);
    SetFocus(play);

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&st));
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);

    MSG msg;
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) { SendMessageW(hwnd, WM_COMMAND, kIdPlay, 0); continue; }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) { st.done = true; continue; }
        if (IsDialogMessageW(hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (st.play) {
        settings.discPath = windowText(st.path);
        settings.resolution = std::clamp(static_cast<int>(SendMessageW(st.combo, CB_GETCURSEL, 0, 0)), 0, 4);
        settings.fullscreen = SendMessageW(st.full, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.display = st.display ? std::max(0, static_cast<int>(SendMessageW(st.display, CB_GETCURSEL, 0, 0))) : 0;
        settings.video = SendMessageW(st.video, CB_GETCURSEL, 0, 0) == 1 ? 1 : 0;
        settings.widescreen = SendMessageW(st.widescreen, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.gpuSharpen = SendMessageW(st.sharpen, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.sharpTextures = SendMessageW(st.textures, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.hdTextures = SendMessageW(st.hdTextures, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.smoothEdges = SendMessageW(st.smooth, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.fog = std::clamp(static_cast<int>(SendMessageW(st.fog, CB_GETCURSEL, 0, 0)), 0, 2);
        settings.infiniteHealth = SendMessageW(st.health, BM_GETCHECK, 0, 0) == BST_CHECKED;
        settings.orbMultiplier = kOrbChoices[std::clamp(static_cast<int>(SendMessageW(st.orbs, CB_GETCURSEL, 0, 0)), 0, 4)];
        saveSettings(settings);
    }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    DestroyWindow(hwnd);
    return st.play;
}

}  // namespace app
