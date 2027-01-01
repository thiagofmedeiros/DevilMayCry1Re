// SPDX-License-Identifier: GPL-3.0+
// Draws of Devil May Cry that only make sense on a 480i television.
#include "PrecompiledHeader.h"

#include "GS/Renderers/HW/GSHwHack.h"
#include "GS/Renderers/HW/GSTextureCache.h"
#include "gs_hd_textures.h"
#include "pcsx2_gs.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>

// The game mixes 25% of the previous field into the new one: everything that moves leaves a slight trail. On hits it
// raises the share. The two fields are drawn at 0 and at page 56, half a line apart, as a television shows them. Enlarged,
// that half line would be a second outline around everything, once above and once below: AlignTrail takes it away.
// DMC1_FIELD_BLEND=1 keeps the original mix, DMC1_FIELD_BLEND=0 leaves the everyday share out.
constexpr u32 other_field = 56 * GS_BLOCKS_PER_PAGE;
constexpr u32 picture_copy = 160 * GS_BLOCKS_PER_PAGE; // where the picture is put aside to be laid down again, blurred or rippling
static bool IsFieldBlend(GSRendererHW& r, u32 from, u32 to)
{
	return r.PRIM->TME && r.PRIM->ABE && r.PRIM->FST && from != to && (from == 0 || from == other_field) &&
		   (to == 0 || to == other_field);
}

// Inside Nightmare the picture is copied to page 160 and laid over itself two pixels to the left and to the right.
static bool IsDreamBlur(GSRendererHW& r, const GSVertex& v, u32 from, u32 to)
{
	if (!r.PRIM->TME || !r.PRIM->ABE || !r.PRIM->FST || (from != 0 && from != other_field) || to != picture_copy)
		return false;
	const int aside = static_cast<int>(v.XYZ.X) - static_cast<int>(r.m_context->XYOFFSET.OFX) - static_cast<int>(v.U);
	return std::abs(aside) >= 16; // sixteenths of a pixel
}

// The sky: far behind everything, without fog or without depth, over a good part of the 512 x 224 picture.
static bool IsSky(GSRendererHW& r)
{
	const GSVertexTrace& vt = r.VertexTrace();
	constexpr float farthest = 64.0f, part = 0.3f * 512 * 224; // depth is larger the nearer a thing is
	if (vt.m_primclass != GS_TRIANGLE_CLASS || (r.PRIM->FGE && !r.m_context->ZBUF.ZMSK) || vt.m_max.p.z >= farthest)
		return false;
	const float width = std::min(vt.m_max.p.x, 512.0f) - std::max(vt.m_min.p.x, 0.0f);
	const float height = std::min(vt.m_max.p.y, 224.0f) - std::max(vt.m_min.p.y, 0.0f);
	return width > 0 && height > 0 && width * height > part;
}

// The smoke in the menus and on the mission pages: small, blurred pictures over the whole screen, mixed with it one after
// the other.
bool GSHwHack::IsMist_DevilMayCry(GSRendererHW& r)
{
	const GSVertexTrace& vt = r.VertexTrace();
	const GIFRegALPHA& mix = r.m_context->ALPHA;
	return vt.m_primclass == GS_TRIANGLE_CLASS && r.m_index->tail == 6 && r.PRIM->TME && r.PRIM->ABE && vt.IsLinear() &&
		   mix.A == 1 && mix.B == 0 && mix.C == 2 && mix.D == 0 && r.m_cached_ctx.TEX0.TW <= 8 && r.m_cached_ctx.TEX0.TH <= 8 &&
		   vt.m_min.p.x <= 0.0f && vt.m_min.p.y <= 0.0f && vt.m_max.p.x >= 512.0f && vt.m_max.p.y >= 223.0f;
}

// Less fog: of what the fog covers, only this part stays (percent; 100 = the PS2's picture).
static std::atomic<u32> s_fog{100};

void pcsx2gs::SetFog(int percent)
{
	s_fog = static_cast<u32>(std::clamp(percent, 0, 100));
}

static void ThinFog(GSVertex* vertices, u32 count)
{
	static const char* const test = std::getenv("DMC1_FOG"); // tests: percent
	const u32 stays = test ? static_cast<u32>(std::atoi(test)) : s_fog.load(std::memory_order_relaxed);
	if (stays >= 100)
		return;
	// The vertices that the next draw goes on with were put aside before, so each is changed once.
	for (u32 i = 0; i < count; i++)
	{
		u32& fog = vertices[i].FOG; // the lowest byte: 255 = none; above it, other things of ours
		fog = (fog & ~0xFFu) | (255 - (255 - (fog & 0xFF)) * stays / 100);
	}
}

static char TrailSwitch()
{
	static const char choice = []() { const char* v = std::getenv("DMC1_FIELD_BLEND"); return v ? v[0] : ' '; }();
	return choice;
}

constexpr u32 everyday_share = 32; // of 128
static bool KeepOriginalBlend()
{
	return TrailSwitch() == '1';
}

// Where the scene of each field was drawn, in sixteenths of a line (the fields differ by half a line).
static u32 s_scene_top[2];

static void NoteSceneTop(GSRendererHW& r, u32 from, u32 to)
{
	if (r.PRIM->TME && from == picture_copy)
		return; // the finished picture through a rippling mesh: always at line 0, but what it shows is still where the scene was
	if (!r.PRIM->FST && r.PRIM->PRIM >= GS_TRIANGLELIST && r.PRIM->PRIM <= GS_TRIANGLEFAN && (to == 0 || to == other_field))
		s_scene_top[to != 0] = r.m_context->XYOFFSET.OFY;
}

// Each point of the previous field exactly over the same point of the new one, so that what stands still stays as sharp as it is.
static int s_trail_down; // how far below it is in its own field, in sixteenths of a line
static bool s_is_trail;  // the draw being made

static void AlignTrail(GSRendererHW& r, GSVertex* vertices, u32 count, u32 to)
{
	constexpr int middle = 8; // of a pixel
	s_trail_down = static_cast<int>(s_scene_top[to != 0]) - static_cast<int>(s_scene_top[to == 0]);
	if (std::abs(s_trail_down) > middle || r.GetUpscaleMultiplier() <= 1.0f)
		return;
	s_is_trail = true;
	for (u32 i = 0; i < count; i++)
	{
		GSVertex& v = vertices[i];
		const int left = static_cast<int>(r.m_context->XYOFFSET.OFX), top = static_cast<int>(r.m_context->XYOFFSET.OFY);
		// What would be outside the other field is left out.
		const int x = std::max(static_cast<int>(v.XYZ.X) - left, -middle), y = std::max(static_cast<int>(v.XYZ.Y) - top, -middle - std::min(s_trail_down, 0));
		v.XYZ.X = static_cast<u16>(x + left);
		v.XYZ.Y = static_cast<u16>(y + top);
		v.U = static_cast<u16>(x + middle);
		v.V = static_cast<u16>(y + middle + s_trail_down);
	}
}

// The rest, which sixteenths of a PS2 pixel are too coarse for: every pixel drawn takes exactly one pixel of the other field.
void GSHwHack::FitTrail_DevilMayCry(GSHWDrawConfig& conf, float scale, float ofx, float ofy, const GSVector2i& size)
{
	if (!s_is_trail)
		return;
	const auto first = [](float offset, float base, float step, int pixels) { // where the console's pixel 0 begins, in pixels drawn
		return (base * step - offset + 1.0f) * 0.5f * static_cast<float>(pixels);
	};
	constexpr float middle = 8.0f, rounding = 0.05f; // the vertex shader takes that much off
	const float down = s_trail_down * scale / 16.0f;
	const float x = first(conf.cb_vs.vertex_offset.x, ofx - rounding, conf.cb_vs.vertex_scale.x, size.x);
	const float y = first(conf.cb_vs.vertex_offset.y, ofy - rounding, conf.cb_vs.vertex_scale.y, size.y);
	conf.cb_vs.texture_offset.x = middle - x * 16.0f / scale;
	conf.cb_vs.texture_offset.y = middle - (y + std::round(down) - down) * 16.0f / scale;
}

// How far each corner of a screen copy is from the place it is taken from, at most (sixteenths of a pixel).
static int FarthestShift(GSRendererHW& r, const GSVertex* vertices, const u16* index, u32 count)
{
	int farthest = 0;
	for (u32 i = 0; i < count; i++)
	{
		const GSVertex& v = vertices[index[i]];
		const int aside = static_cast<int>(v.XYZ.X) - static_cast<int>(r.m_context->XYOFFSET.OFX) - static_cast<int>(v.U);
		const int down = static_cast<int>(v.XYZ.Y) - static_cast<int>(r.m_context->XYOFFSET.OFY) - static_cast<int>(v.V);
		farthest = std::max({farthest, std::abs(aside), std::abs(down)});
	}
	return farthest;
}

// Tests: DMC1_BLEND_TRACE=1 lists every draw that has a field as its texture (shift: only with fst1).
static void TraceScreenCopy(GSRendererHW& r, const GSVertex& v, u32 from, u32 to, u32 share, int shift, u32 count)
{
	static const bool on = std::getenv("DMC1_BLEND_TRACE") != nullptr;
	if (!on || !r.PRIM->TME || (from != 0 && from != other_field && from != picture_copy))
		return;
	const GIFRegALPHA& m = r.m_context->ALPHA;
	std::printf("[blend] %x>%x abe%d fst%d abcd%d%d%d%d share%d shift%d n%d at %d,%d from %d,%d scenes %u,%u this %u\n", from, to, int(r.PRIM->ABE), int(r.PRIM->FST),
		int(m.A), int(m.B), int(m.C), int(m.D), share, shift, count, int(v.XYZ.X) - int(r.m_context->XYOFFSET.OFX), int(v.XYZ.Y) - int(r.m_context->XYOFFSET.OFY),
		int(v.U), int(v.V), s_scene_top[0], s_scene_top[1], u32(r.m_context->XYOFFSET.OFY));
}

bool GSHwHack::GSC_DevilMayCry(GSRendererHW& r, int& skip)
{
	s_is_trail = false;
	if (r.PRIM->FGE)
		ThinFog(r.m_vertex->buff, r.m_vertex->tail);
	const u32 from = r.m_cached_ctx.TEX0.TBP0, to = r.m_cached_ctx.FRAME.Block();
	// The renderer has not worked out its own alpha range yet at this point.
	const u32 share = r.m_context->ALPHA.C == 2 ? r.m_context->ALPHA.FIX : r.m_vertex->buff[r.m_index->buff[0]].RGBAQ.A;
	const int shift = r.PRIM->TME && r.PRIM->FST && (from == 0 || from == other_field) ? FarthestShift(r, r.m_vertex->buff, r.m_index->buff, r.m_index->tail) : 0;
	NoteSceneTop(r, from, to);
	TraceScreenCopy(r, r.m_vertex->buff[r.m_index->buff[0]], from, to, share, shift, r.m_index->tail);
	if (KeepOriginalBlend() || !IsFieldBlend(r, from, to))
		return true;
	// Moved or enlarged, it is another effect: the zoom when Dante goes through a door, with the everyday share too.
	constexpr int in_place = 16;
	if (shift >= in_place)
		return true;
	if (share <= everyday_share && TrailSwitch() == '0')
		skip = 1;
	else if (r.m_context->ALPHA.C != 1) // the share comes with the draw, or is a fixed one in the scenes with a heavy blur
		AlignTrail(r, r.m_vertex->buff, r.m_vertex->tail, to);
	return true;
}

// The stronger layers are as soft as the console's own picture. Sharp, they would be a row of thin copies of every edge.
bool GSHwHack::OI_DevilMayCry(GSRendererHW& r, GSTexture* rt, GSTexture* ds, GSTextureCache::Source* t)
{
	if (t && t->m_from_hash_cache && !t->m_from_hash_cache->is_replacement && (IsSky(r) || IsMist_DevilMayCry(r)))
		hdtextures::MarkSoft(t->m_from_hash_cache);
	if (!rt || !t || !t->m_from_target || !t->m_shared_texture || KeepOriginalBlend())
		return true;
	const u32 from = r.m_cached_ctx.TEX0.TBP0, to = r.m_cached_ctx.FRAME.Block();
	// The everyday trail lies exactly over what stands still, which keeps its detail.
	const bool everyday = r.m_context->ALPHA.C == 0 && r.m_vertex->buff[r.m_index->buff[0]].RGBAQ.A <= everyday_share;
	const int pixels = IsFieldBlend(r, from, to) ? !everyday : IsDreamBlur(r, r.m_vertex->buff[0], from, to) ? 2 : 0; // as wide as the steps between the copies
	const int factor = pixels * static_cast<int>(std::lround(t->GetScale()));
	if (factor < 2)
		return true;
	GSTexture* const sharp = t->m_texture;
	const GSVector2i size = sharp->GetSize(), small((size.x + factor - 1) / factor, (size.y + factor - 1) / factor);
	GSTexture* const native = g_gs_device->CreateRenderTarget(small, sharp->GetFormat(), false);
	GSTexture* const soft = native ? g_gs_device->CreateRenderTarget(size, sharp->GetFormat(), false) : nullptr;
	if (soft)
	{
		g_gs_device->FilteredDownsampleTexture(sharp, native, factor, GSVector2i(0, 0), GSVector4(0.0f, 0.0f, static_cast<float>(small.x), static_cast<float>(small.y)));
		g_gs_device->StretchRect(native, soft, ShaderConvert::COPY, Biln);
		g_texture_cache->ReplaceForThisDraw(t, soft);
	}
	if (native)
		g_gs_device->Recycle(native);
	return true;
}

void GSTextureCache::ReplaceForThisDraw(Source* src, GSTexture* tex)
{
	if (src != m_temporary_source)
	{
		m_src.RemoveAt(src, false);
		InvalidateTemporarySource();
		m_temporary_source = src; // goes, with its texture, after the draw
	}
	src->m_texture = tex;
	src->m_shared_texture = false;
	m_target_memory_usage += tex->GetMemUsage(); // what the source takes off again when it goes
}
