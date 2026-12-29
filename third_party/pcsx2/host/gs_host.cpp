// SPDX-License-Identifier: GPL-3.0+
// The recompiled game's side of PCSX2's GS (see include/pcsx2_gs.h).
#include "PrecompiledHeader.h"

#include "gs_hd_textures.h"
#include "gs_movie.h"
#include "gs_subtitles.h"
#include "pcsx2_gs.h"

#include "Config.h"
#include "GS/GS.h"
#include "GS/GSPerfMon.h"
#include "GS/GSRegs.h"
#include "GS/Renderers/Common/GSDevice.h"
#include "GS/Renderers/Common/GSRenderer.h"
#include "PerformanceMetrics.h"
#include "common/Console.h"
#include "common/FileSystem.h"
#include "common/RedtapeWindows.h"

#include <immintrin.h>

namespace
{
alignas(32) u8 s_regs[0x2000];
WindowInfo s_window;
float s_gpuMs = 0.0f;
float s_aspect = 0.0f;
bool s_open = false;

// Callers run guest floating point settings; the engine expects the default ones.
struct HostFpu
{
	unsigned saved = _mm_getcsr();
	HostFpu() { _mm_setcsr(0x1F80u); }
	~HostFpu() { _mm_setcsr(saved); }
};

void WriteReg(size_t offset, u64 value) { std::memcpy(s_regs + offset, &value, sizeof(value)); }
} // namespace

std::optional<WindowInfo> Host::AcquireRenderWindow(bool) { return s_window; }
void PerformanceMetrics::OnGPUPresent(float gpu_time, u64, u64) { s_gpuMs = gpu_time; }

// Which of the present shaders (s_tv_shader_indices): both make the picture smaller by averaging.
constexpr u8 ShowPlain = 7, ShowSharpened = 6;
static bool s_smooth = true, s_fxaa = false;
static std::atomic<bool> s_sharpen{false};

bool pcsx2gs::Open(const Options& o)
{
	HostFpu fpu;
	Log::SetConsoleOutputLevel(o.verbose ? LOGLEVEL_DEV : LOGLEVEL_WARNING);

	RECT rc = {};
	GetClientRect(static_cast<HWND>(o.window), &rc);
	s_window.type = WindowInfo::Type::Win32;
	s_window.window_handle = o.window;
	s_window.surface_width = static_cast<u32>(std::max<LONG>(1, rc.right - rc.left));
	s_window.surface_height = static_cast<u32>(std::max<LONG>(1, rc.bottom - rc.top));

	EmuFolders::Cache = o.cacheDir;
	if (!EmuFolders::Cache.empty())
		FileSystem::EnsureDirectoryExists(EmuFolders::Cache.c_str(), true);

	Pcsx2Config::GSOptions& gs = EmuConfig.GS;
	// PS2X_GS_RENDERER=sw (tests): the exact, slow renderer at the console's own resolution, to compare pictures with.
	const char* renderer = std::getenv("PS2X_GS_RENDERER");
	gs.Renderer = (renderer && std::string_view(renderer) == "sw") ? GSRendererType::SW : GSRendererType::DX11;
	gs.SWExtraThreads = 6;
	gs.UpscaleMultiplier = o.upscale;
	// Averaging alone leaves traces of the steps that FXAA, on the larger picture, takes away. At the PS2's own
	// resolution there is nothing to average and it would only blur.
	s_fxaa = s_smooth && o.upscale > 1.0f;
	gs.FXAA = s_fxaa;
	gs.TVShader = ShowPlain;
	gs.DisableShaderCache = EmuFolders::Cache.empty();
	gs.SkipDuplicateFrames = false;
	gs.OsdShowIndicators = false;
	// PCSX2's own settings for this game (GameIndex.yaml, SLUS-20216).
	gs.ManualUserHacks = true;
	gs.UserHacks_DisablePartialInvalidation = true;
	gs.UserHacks_HalfPixelOffset = GSHalfPixelOffset::Special;
	gs.HWMipmap = false;
	// Lights that add more than their own colour (the lamps on the walls) are too dark below this level.
	gs.AccurateBlendingUnit = AccBlendLevel::Full;
	if (const char* v = std::getenv("PS2X_GS_BLENDING")) // tests: 0 (fastest) to 5 (exact)
		gs.AccurateBlendingUnit = static_cast<AccBlendLevel>(std::clamp(std::atoi(v), 0, 5));
	gs.GetSkipCountFunctionId = GSLookupGetSkipCountFunctionId("GSC_DevilMayCry");
	gs.BeforeDrawFunctionId = GSLookupBeforeDrawFunctionId("OI_DevilMayCry");
	gs.AspectRatio = o.widescreen ? AspectRatioType::R16_9 : AspectRatioType::R4_3;
	EmuConfig.CurrentAspectRatio = gs.AspectRatio;
	// Tell gs_hd_textures.cpp about every texture.
	gs.LoadTextureReplacements = gs.DumpReplaceableTextures = gs.DumpPaletteTextures = gs.DumpDirectTextures = true;

	// Mailbox: a finished field is shown at the next refresh without tearing, and never holds up the game.
	s_open = GSopen(gs, gs.Renderer, s_regs, GSVSyncMode::Mailbox, false);
	if (s_open)
	{
		g_gs_device->SetGPUTimingEnabled(true);
		subtitles::Open(o.outputHeight);
		const std::string cache = o.cacheDir;
		hdtextures::Open(cache + "/../shaders/textures.net", cache.empty() ? cache : cache + "/../texture_cache");
	}
	return s_open;
}

void pcsx2gs::Close()
{
	HostFpu fpu;
	subtitles::Close();
	movie::Close();
	hdtextures::Close();
	if (s_open)
		GSclose();
	s_open = false;
}

void pcsx2gs::SetSharpTextures(bool on)
{
	hdtextures::Enable(on);
}

void pcsx2gs::SetHdCollectionTextures(bool on)
{
	hdtextures::UseHdCollection(on);
}

void pcsx2gs::Transfer(const uint8_t* packet, uint32_t qwc)
{
	HostFpu fpu;
	GSgifTransfer(packet, qwc);
}

void pcsx2gs::ResetPath()
{
	HostFpu fpu;
	GSgifSoftReset(1);
}

void pcsx2gs::ReadBack(uint8_t* dst, uint32_t qwc)
{
	HostFpu fpu;
	GSInitAndReadFIFO(dst, qwc);
}

void pcsx2gs::Vsync(const DisplayRegs& r, bool registersWritten)
{
	HostFpu fpu;
	const u64 values[15] = {r.pmode, r.smode1, r.smode2, r.srfsh, r.synch1, r.synch2, r.syncv, r.dispfb1, r.display1,
		r.dispfb2, r.display2, r.extbuf, r.extdata, r.extwrite, r.bgcolor};
	for (size_t i = 0; i < std::size(values); i++)
		WriteReg(i * 16, values[i]);
	WriteReg(0x1000, r.csr);
	WriteReg(0x1010, r.imr);
	WriteReg(0x1040, r.busdir);
	WriteReg(0x1080, r.siglblid);
	subtitles::Field();
	GSvsync((r.csr & 0x2000) ? 0 : 1, registersWritten);
}

void pcsx2gs::DumpDraws(const char* dir)
{
	GSConfig.DumpGSData = GSConfig.SaveInfo = GSConfig.SaveRT = GSConfig.SaveTexture = dir != nullptr;
	if (dir)
	{
		GSConfig.HWDumpDirectory = GSConfig.SWDumpDirectory = dir;
		GSConfig.SaveDrawStart = GSConfig.SaveFrameStart = 0;
		GSConfig.SaveDrawCount = GSConfig.SaveFrameCount = -1;
		GSConfig.SaveDrawBy = GSConfig.SaveFrameBy = 1;
	}
}

void pcsx2gs::Resize(uint32_t width, uint32_t height)
{
	HostFpu fpu;
	if (!s_open || (width == s_window.surface_width && height == s_window.surface_height))
		return;
	s_window.surface_width = width;
	s_window.surface_height = height;
	GSResizeDisplayWindow(width, height, 1.0f);
}

void pcsx2gs::SetSmoothEdges(bool on)
{
	s_smooth = on;
}

bool pcsx2gs::SmoothEdges()
{
	return s_smooth;
}

void pcsx2gs::SetSharpen(bool on)
{
	s_sharpen = on;
}

void pcsx2gs::SetPicture(float aspect, float bars, bool movie)
{
	GSConfig.FXAA = s_fxaa && !movie;
	GSConfig.TVShader = s_sharpen && !movie ? ShowSharpened : ShowPlain;
	GSConfig.Crop[1] = GSConfig.Crop[3] = static_cast<int>(bars * 448.0f + 0.5f); // in lines of the PS2 picture
	if (aspect == s_aspect)
		return;
	s_aspect = aspect;
	EmuConfig.CurrentAspectRatio = AspectRatioType::RAuto4_3_3_2;
	EmuConfig.CurrentCustomAspectRatio = aspect;
}

bool pcsx2gs::Snapshot(uint32_t width, uint32_t height, std::vector<uint32_t>& pixels, uint32_t& w, uint32_t& h)
{
	HostFpu fpu;
	if (!s_open || !GSSaveSnapshotToMemory(width, height, true, false, &w, &h, &pixels))
		return false;
	subtitles::Blend(pixels.data(), w, h);
	return true;
}

void pcsx2gs::SetSubtitle(const char* text, float left, float top, bool more)
{
	subtitles::Set({text, left, top, more});
}

pcsx2gs::Stats pcsx2gs::GetStats()
{
	Stats s = {};
	s.drawCalls = g_perfmon.Get(GSPerfMon::DrawCalls);
	s.renderPasses = g_perfmon.Get(GSPerfMon::RenderPasses);
	s.readbacks = g_perfmon.Get(GSPerfMon::Readbacks);
	s.uploads = g_perfmon.Get(GSPerfMon::TextureUploads);
	s.barriers = g_perfmon.Get(GSPerfMon::Barriers);
	s.gpuMs = s_gpuMs;
	return s;
}

bool pcsx2gs::SaveState(std::vector<uint8_t>& out)
{
	HostFpu fpu;
	if (!s_open)
		return false;
	freezeData data = {};
	GSfreeze(FreezeAction::Size, &data);
	out.resize(data.size);
	data.data = out.data();
	const bool readback = GSConfig.UserHacks_ReadTCOnClose;
	GSConfig.UserHacks_ReadTCOnClose = true; // bring what only the GPU has back to video memory
	const bool ok = GSfreeze(FreezeAction::Save, &data) == 0;
	GSConfig.UserHacks_ReadTCOnClose = readback;
	return ok;
}

bool pcsx2gs::LoadState(const std::vector<uint8_t>& in)
{
	HostFpu fpu;
	freezeData data = {static_cast<int>(in.size()), const_cast<u8*>(in.data())};
	return s_open && GSfreeze(FreezeAction::Load, &data) == 0;
}
