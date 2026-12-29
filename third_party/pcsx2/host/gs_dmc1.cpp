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
#include <cstdlib>

// The game mixes 25% of the previous field into the new one. A television softens that into a slight
// motion trail; at high resolution it is a dark double outline around everything while the camera moves.
// On hits it raises the share: that is its motion blur, and it stays.
// The two fields are drawn at 0 and at page 56. DMC1_FIELD_BLEND=1 keeps the original mix.
constexpr u32 other_field = 56 * GS_BLOCKS_PER_PAGE;
static bool IsFieldBlend(GSRendererHW& r, u32 from, u32 to)
{
	return r.PRIM->TME && r.PRIM->ABE && r.PRIM->FST && from != to && (from == 0 || from == other_field) &&
		   (to == 0 || to == other_field);
}

// Inside Nightmare the picture is copied to page 160 and laid over itself two pixels to the left and to the right.
static bool IsDreamBlur(GSRendererHW& r, const GSVertex& v, u32 from, u32 to)
{
	if (!r.PRIM->TME || !r.PRIM->ABE || !r.PRIM->FST || (from != 0 && from != other_field) || to != 160 * GS_BLOCKS_PER_PAGE)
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

static bool KeepOriginalBlend()
{
	static const bool keep = []() { const char* v = std::getenv("DMC1_FIELD_BLEND"); return v && v[0] == '1'; }();
	return keep;
}

bool GSHwHack::GSC_DevilMayCry(GSRendererHW& r, int& skip)
{
	constexpr u32 television_share = 32; // of 128
	if (r.PRIM->FGE)
		ThinFog(r.m_vertex->buff, r.m_vertex->tail);
	if (KeepOriginalBlend() || !IsFieldBlend(r, r.m_cached_ctx.TEX0.TBP0, r.m_cached_ctx.FRAME.Block()))
		return true;
	// The renderer has not worked out its own alpha range yet at this point.
	const u32 share = r.m_context->ALPHA.C == 2 ? r.m_context->ALPHA.FIX : r.m_vertex->buff[r.m_index->buff[0]].RGBAQ.A;
	if (share <= television_share)
		skip = 1;
	return true;
}

// These layers are as soft as the console's own picture. Sharp, they would be a row of thin copies of every edge.
bool GSHwHack::OI_DevilMayCry(GSRendererHW& r, GSTexture* rt, GSTexture* ds, GSTextureCache::Source* t)
{
	if (t && t->m_from_hash_cache && !t->m_from_hash_cache->is_replacement && (IsSky(r) || IsMist_DevilMayCry(r)))
		hdtextures::MarkSoft(t->m_from_hash_cache);
	if (!rt || !t || !t->m_from_target || !t->m_shared_texture || KeepOriginalBlend())
		return true;
	const u32 from = r.m_cached_ctx.TEX0.TBP0, to = r.m_cached_ctx.FRAME.Block();
	const int pixels = IsFieldBlend(r, from, to) ? 1 : IsDreamBlur(r, r.m_vertex->buff[0], from, to) ? 2 : 0; // as wide as the steps between the copies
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
