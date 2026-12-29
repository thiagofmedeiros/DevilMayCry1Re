// SPDX-License-Identifier: GPL-3.0+
// What the GS expects from the rest of PCSX2 (emulator core, user interface, capture, texture packs): none of
// that exists in the recompiled game, so these are the empty versions.
#include "PrecompiledHeader.h"

#include "Config.h"
#include "Counters.h"
#include "DebugTools/Debug.h"
#include "GS.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSDump.h"
#include "GS/GSPng.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "Host/AudioStream.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "MTGS.h"
#include "Memory.h"
#include "PerformanceMetrics.h"
#include "R5900.h"
#include "SIO/Memcard/MemoryCardFile.h"
#include "SIO/Pad/Pad.h"
#include "USB/USB.h"
#include "VMManager.h"
#include "common/CrashHandler.h"
#include "common/HostSys.h"
#include "common/Image.h"
#include "common/Perf.h"
#include "common/RedtapeWindows.h"

#include <cstdio>

// ---- emulator state ----
alignas(__pagealignsize) u8 eeHw[Ps2MemSize::Hardware];
alignas(16) cpuRegistersPack _cpuRegistersPack;
bool FMVstarted = false;

const char* ReportVideoMode() { return "NTSC"; }
const char* ReportInterlaceMode() { return "Interlaced"; }
double GetVerticalFrequency() { return 59.94; }

u8* SysMemory::GetCodePtr(size_t offset)
{
	// Only the software rasteriser's generated code lives here.
	static u8* const code = static_cast<u8*>(
		VirtualAlloc(nullptr, HostMemoryMap::SWrecSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
	return code + (offset - HostMemoryMap::SWrecOffset);
}

PageFaultHandler::HandlerResult PageFaultHandler::HandlePageFault(void*, void*, bool)
{
	return HandlerResult::ExecuteNextHandler;
}
void CrashHandler::WriteDumpForCaller() {}

bool VMManager::HasValidVM() { return true; }
std::string VMManager::GetDiscSerial() { return "SLUS-20216"; }
std::string VMManager::GetTitle(bool) { return "Devil May Cry"; }
u32 VMManager::GetDiscCRC() { return 0; }
const std::vector<u32>& VMManager::Internal::GetSoftwareRendererProcessorList()
{
	static const std::vector<u32> none;
	return none;
}

void MTGS::RunOnGSThread(AsyncCallType func) { func(); }
void MTGS::ApplySettings() {}
void MTGS::ToggleSoftwareRendering() {}
void MTGS::WaitGS(bool, bool, bool) {}

// ---- application ----
const char* Host::TranslateToCString(const std::string_view, const std::string_view msg) { return msg.data(); }
std::string_view Host::TranslateToStringView(const std::string_view, const std::string_view msg) { return msg; }
std::string Host::TranslateToString(const std::string_view, const std::string_view msg) { return std::string(msg); }
bool Host::GetBaseBoolSettingValue(const char*, const char*, bool default_value) { return default_value; }
std::string Host::GetStringSettingValue(const char*, const char*, const char* default_value) { return default_value; }
void Host::AddIconOSDMessage(std::string, const char*, const std::string_view message, float)
{
	std::fprintf(stderr, "[pcsx2-gs] %.*s\n", static_cast<int>(message.size()), message.data());
}
void Host::AddKeyedOSDMessage(std::string, std::string message, float)
{
	std::fprintf(stderr, "[pcsx2-gs] %s\n", message.c_str());
}
void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
	std::fprintf(stderr, "[pcsx2-gs] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(),
		static_cast<int>(message.size()), message.data());
}
void Host::RunOnCPUThread(std::function<void()>, bool) {}
bool Host::IsFullscreen() { return false; }
void Host::SetFullscreen(bool) {}
void Host::BeginPresentFrame() {}
void Host::ReleaseRenderWindow() {}

bool ImGuiManager::Initialize() { return true; }
void ImGuiManager::Shutdown(bool) {}
void ImGuiManager::WindowResized() {}
void ImGuiManager::RequestScaleUpdate() {}
void ImGuiManager::ReloadFonts() {}
void ImGuiManager::NewFrame() {}
void ImGuiManager::SkipFrame() {}
void ImGuiManager::RenderOSD() {}
float FullscreenUI::GetBackgroundBlurScale() { return 0.0f; }
void FullscreenUI::Render() {}

// ---- capture, dumps, screenshots ----
bool GSCapture::BeginCapture(float, GSVector2i, float, std::string) { return false; }
bool GSCapture::DeliverVideoFrame(GSTexture*) { return false; }
void GSCapture::EndCapture() {}
bool GSCapture::IsCapturing() { return false; }
bool GSCapture::IsCapturingVideo() { return false; }
GSVector2i GSCapture::GetSize() { return GSVector2i(0, 0); }
std::string GSCapture::GetNextCaptureFileName() { return {}; }
void GSCapture::Flush() {}

bool GSDumpReplayer::IsReplayingDump() { return false; }
bool GSDumpReplayer::IsRunner() { return false; }
void GSDumpReplayer::RenderUI() {}
void GSDumpReplayer::UpdateGSStats() {}
GSDumpBase::~GSDumpBase() = default;
void GSDumpBase::ReadFIFO(u32) {}
void GSDumpBase::Transfer(int, const u8*, size_t) {}
bool GSDumpBase::VSync(int, bool, const GSPrivRegSet*) { return true; }
std::unique_ptr<GSDumpBase> GSDumpBase::CreateUncompressedDump(const std::string&, const std::string&, u32, u32, u32,
	const u32*, const freezeData&, const GSPrivRegSet*) { return {}; }
std::unique_ptr<GSDumpBase> GSDumpBase::CreateXzDump(const std::string&, const std::string&, u32, u32, u32,
	const u32*, const freezeData&, const GSPrivRegSet*) { return {}; }
std::unique_ptr<GSDumpBase> GSDumpBase::CreateZstDump(const std::string&, const std::string&, u32, u32, u32,
	const u32*, const freezeData&, const GSPrivRegSet*) { return {}; }
bool GSPng::Save(GSPng::Format, const std::string&, const u8*, int, int, int, int, bool) { return false; }

RGBA8Image::RGBA8Image() = default;
RGBA8Image::RGBA8Image(RGBA8Image&& move) : Image<u32>(std::move(move)) {}
RGBA8Image::RGBA8Image(u32 width, u32 height, std::vector<u32> pixels)
	: Image<u32>(width, height, std::move(pixels))
{
}
bool RGBA8Image::SaveToFile(const char*, u8) const { return false; }
bool RGBA8Image::SaveToFile(const char*, std::FILE*, u8) const { return false; }

// ---- texture packs ----
void GSTextureReplacements::Initialize() {}
void GSTextureReplacements::GameChanged() {}
void GSTextureReplacements::ReloadReplacementMap() {}
void GSTextureReplacements::UpdateConfig(Pcsx2Config::GSOptions&) {}
void GSTextureReplacements::Shutdown() {}
bool GSTextureReplacements::HasAnyReplacementTextures() { return false; }
bool GSTextureReplacements::HasReplacementTextureWithOtherPalette(const GSTextureCache::HashCacheKey&) { return false; }
GSTexture* GSTextureReplacements::LookupReplacementTexture(
	const GSTextureCache::HashCacheKey&, bool, bool*, std::pair<u8, u8>*)
{
	return nullptr;
}
// DumpTexture, ProcessAsyncLoadedTextures: gs_hd_textures.cpp

// ---- measurements ----
bool PerformanceMetrics::IsSavingMetrics() { return false; }
void PerformanceMetrics::StartSavingMetrics(u32) {}
void PerformanceMetrics::DumpSavedMetrics() {}
PerformanceMetrics::InternalFPSMethod PerformanceMetrics::GetInternalFPSMethod() { return InternalFPSMethod::None; }
void PerformanceMetrics::SetGSSWThreadCount(u32) {}
void PerformanceMetrics::SetGSSWThread(u32, Threading::ThreadHandle) {}
void PerformanceMetrics::Update(bool, bool, bool) {}

Perf::Group Perf::any("");
void Perf::Group::RegisterKey(const void*, size_t, const char*, u64) {}

// ---- devices that do not exist here (referenced by the settings file code only) ----
std::string Pad::GetConfigSection(u32) { return "Pad"; }
Pad::ControllerType Pad::GetDefaultPadType(u32) { return Pad::ControllerType::NotConnected; }
const Pad::ControllerInfo* Pad::GetControllerInfo(Pad::ControllerType) { return nullptr; }
const Pad::ControllerInfo* Pad::GetControllerInfoByName(const std::string_view) { return nullptr; }
std::string USB::GetConfigSection(int) { return "USB"; }
s32 USB::DeviceTypeNameToIndex(const std::string_view) { return -1; }
const char* USB::DeviceTypeIndexToName(s32) { return "None"; }
std::optional<AudioBackend> AudioStream::ParseBackendName(const char*) { return std::nullopt; }
const char* AudioStream::GetBackendName(AudioBackend) { return "Null"; }
void AudioStreamParameters::LoadSave(SettingsWrapper&, const char*) {}
std::string FileMcd_GetDefaultName(uint) { return {}; }
uint FileMcd_GetMtapPort(uint) { return 0; }
uint FileMcd_GetMtapSlot(uint) { return 0; }
bool FileMcd_IsMultitapSlot(uint) { return false; }
