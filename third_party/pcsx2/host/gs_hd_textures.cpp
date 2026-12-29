// Every texture of the game at 4 times its resolution, made ahead by tools/make_textures.py with a big network, or from
// the HD Collection's (tools/hd_textures.py) where that is chosen. Those
// it does not have are made while playing with a small one, small ones at 8 times (see gs_upscaler.h).
//
// The texture cache tells about each texture it makes (DumpTexture). One that is still in use a moment later is not
// part of a movie: it goes to the upscaler's thread, and the result takes the place of the original in the cache.
// Results are kept in memory and in a folder (gs_texture_store.h), so a room seen before is sharp at once. PS2X_TEXTURE_DUMP=folder writes the originals (tests).
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GS/Renderers/HW/GSRendererHW.h"
#include "GS/GSLocalMemory.h"
#include "GS/GSUtil.h"
#include "gs_hd_textures.h"
#include "gs_texture_store.h"
#include "gs_upscaler.h"
#include "common/RedtapeWindows.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

namespace
{
	using Key = GSTextureCache::HashCacheKey;

	constexpr int kSmallest = 8, kLargest = 512;
	constexpr int kTwice = 256;             // up to this size one pass is not enough for a 4K picture
	constexpr u64 kStillThere = 10;         // fields until a texture counts as one that stays
	constexpr size_t kKept = 2048u << 20;   // bytes of results kept in memory
	constexpr size_t kPerField = 3u << 20;  // bytes given to the graphics card in one field

	struct Sheet // what a picture is cut out of
	{
		std::vector<u32> pixels;
		int width = 0, height = 0, x = 0, y = 0;
	};
	struct Texture
	{
		int width = 0, height = 0;
		std::vector<u32> original, sharp;
		Sheet sheet;
		u64 first = 0, seen = 0; // fields
		std::pair<u8, u8> alpha = {0, 255}; // lowest and highest of the sharp one
		bool waiting = false; // for the time above, or for the upscaler
		bool soft = false;    // of the sky
	};
	struct Job
	{
		Key key;
		int width, height;
		bool wrap, soft;
		std::vector<u32> pixels;
		Sheet sheet;
		std::pair<u8, u8> alpha = {0, 255};
	};

	std::atomic<bool> s_on{true};
	std::atomic<bool> s_hd{false}; // those of the HD Collection first
	std::unordered_map<Key, Texture, GSTextureCache::HashCacheKeyHash> s_textures;
	std::vector<Key> s_new, s_ready; // seen a moment ago; sharp, to be put in the cache
	size_t s_kept = 0;
	struct // the texture on its way to the graphics card, a part in each field
	{
		Key key;
		GSTexture* texture = nullptr;
		int width = 0, height = 0, done = 0; // rows
	} s_sending;
	u64 s_field = 0;

	std::thread s_thread;
	std::mutex s_mutex;
	std::condition_variable s_wake;
	std::deque<Job> s_jobs, s_results;
	bool s_stop = false;

	const char* DumpFolder()
	{
		static const char* const folder = std::getenv("PS2X_TEXTURE_DUMP");
		return folder;
	}

	// Half the size: the second pass works best on a picture that is sharp already.
	std::vector<u32> Halved(const std::vector<u32>& p, int width, int height)
	{
		std::vector<u32> out(static_cast<size_t>(width / 2) * (height / 2));
		for (int y = 0; y < height / 2; y++)
			for (int x = 0; x < width / 2; x++)
			{
				const u32* const a = &p[static_cast<size_t>(y) * 2 * width + x * 2];
				u32 even = 0x00020002, odd = 0x00020002;
				for (const u32 v : {a[0], a[1], a[width], a[width + 1]})
					even += v & 0x00FF00FF, odd += (v >> 8) & 0x00FF00FF;
				out[static_cast<size_t>(y) * (width / 2) + x] = ((even >> 2) & 0x00FF00FF) | (((odd >> 2) & 0x00FF00FF) << 8);
			}
		return out;
	}

	// The clouds are blurred on purpose; the network makes rocks of them. So the sky is only enlarged, through a
	// cubic curve: no corners of the original pixels, and hardly any of its dither.
	std::vector<u32> Enlarge(const std::vector<u32>& original, int width, int height, int times, bool wrap)
	{
		const auto at = [wrap](int i, int size) { return wrap ? (i + size) % size : std::clamp(i, 0, size - 1); };
		struct Weights { int first; float w[4]; };
		const auto curve = [times](int i) {
			const float place = (i + 0.5f) / times - 0.5f, floor = std::floor(place), t = place - floor;
			return Weights{static_cast<int>(floor) - 1, {(1 - t) * (1 - t) * (1 - t) / 6, (4 - 6 * t * t + 3 * t * t * t) / 6,
				(1 + 3 * t + 3 * t * t - 3 * t * t * t) / 6, t * t * t / 6}};
		};
		const auto load = [](u32 v) { return _mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_cvtsi32_si128(static_cast<int>(v)))); };
		std::vector<__m128> wide(static_cast<size_t>(width) * times * height);
		for (int y = 0; y < height; y++)
			for (int x = 0; x < width * times; x++)
			{
				const Weights c = curve(x);
				__m128 sum = _mm_setzero_ps();
				for (int k = 0; k < 4; k++)
					sum = _mm_add_ps(sum, _mm_mul_ps(load(original[static_cast<size_t>(y) * width + at(c.first + k, width)]), _mm_set1_ps(c.w[k])));
				wide[static_cast<size_t>(y) * width * times + x] = sum;
			}
		std::vector<u32> out(static_cast<size_t>(width) * times * height * times);
		for (int y = 0; y < height * times; y++)
		{
			const Weights c = curve(y);
			for (int x = 0; x < width * times; x++)
			{
				__m128 sum = _mm_setzero_ps();
				for (int k = 0; k < 4; k++)
					sum = _mm_add_ps(sum, _mm_mul_ps(wide[static_cast<size_t>(at(c.first + k, height)) * width * times + x], _mm_set1_ps(c.w[k])));
				const __m128i v = _mm_cvtps_epi32(sum);
				out[static_cast<size_t>(y) * width * times + x] = static_cast<u32>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(v, v), v)));
			}
		}
		return out;
	}

	int Times(int width, int height) { return std::max(width, height) > kTwice ? gsup::kTimes : gsup::kTimes * gsup::kTimes / 2; }

	std::vector<u32> Sharpen(gsup::Upscaler& upscaler, const std::vector<u32>& original, int width, int height, bool wrap)
	{
		std::vector<u32> sharp = upscaler.Run(original.data(), width, height, wrap);
		if (sharp.empty() || std::max(width, height) > kTwice)
			return sharp;
		sharp = Halved(sharp, width * gsup::kTimes, height * gsup::kTimes);
		return upscaler.Run(sharp.data(), width * gsup::kTimes / 2, height * gsup::kTimes / 2, wrap);
	}

	// The menus are cut out of sheets, which the tool makes whole. A sheet may fill only the upper part of its texture:
	// the rest belongs to something else.
	class Sheets
	{
		static constexpr int times = 4;
		struct Known
		{
			std::vector<u32> pixels, sharp; // sharp is empty when the tool did not make it
			int height = 0; // of the sheet
		};
		std::deque<Known> m_known;

		const Known& Find(TextureStore& best, const std::vector<u32>& pixels, int width, int height)
		{
			for (const Known& k : m_known)
				if (k.pixels == pixels)
					return k;
			if (m_known.size() == 4)
				m_known.pop_front();
			Known& add = m_known.emplace_back();
			add.pixels = pixels;
			for (const int rows : {height, height * 7 / 8, height / 2, height / 4})
			{
				const std::vector<u32> top(pixels.begin(), pixels.begin() + static_cast<size_t>(rows) * width);
				if (rows >= kSmallest && best.Load(top, width, rows, add.sharp) && add.sharp.size() == top.size() * times * times)
				{
					add.height = rows;
					return add;
				}
			}
			add.sharp.clear();
			return add;
		}

		// What lies next to the picture in its sheet shines through along the edges. Nothing there may be lighter or
		// darker than the picture's own pixels around that place.
		static void CleanEdges(const std::vector<u32>& original, int width, int height, std::vector<u32>& sharp)
		{
			constexpr int edge = 5;
			for (int y = 0; y < height; y++)
				for (int x = 0; x < width; x++)
				{
					if (x == edge && y >= edge && y < height - edge && width > 2 * edge)
						x = width - edge;
					__m128i low = _mm_set1_epi8(-1), high = _mm_setzero_si128();
					for (int v = std::max(y - 2, 0); v <= std::min(y + 2, height - 1); v++)
						for (int u = std::max(x - 2, 0); u <= std::min(x + 2, width - 1); u++)
						{
							const __m128i c = _mm_set1_epi32(static_cast<int>(original[static_cast<size_t>(v) * width + u]));
							low = _mm_min_epu8(low, c), high = _mm_max_epu8(high, c);
						}
					for (int row = 0; row < times; row++)
					{
						__m128i* const at = reinterpret_cast<__m128i*>(&sharp[(static_cast<size_t>(y) * times + row) * width * times + x * times]);
						_mm_storeu_si128(at, _mm_min_epu8(_mm_max_epu8(_mm_loadu_si128(at), low), high));
					}
				}
		}

	public:
		bool Load(TextureStore& best, const Job& job, const std::vector<u32>& original, std::vector<u32>& sharp)
		{
			const bool cut = !job.sheet.pixels.empty();
			const int width = cut ? job.sheet.width : job.width, height = cut ? job.sheet.height : job.height;
			const Known& known = Find(best, cut ? job.sheet.pixels : original, width, height);
			if (known.sharp.empty() || (cut && job.sheet.y + job.height > known.height))
				return false;
			sharp.clear();
			sharp.reserve(static_cast<size_t>(job.width) * job.height * times * times);
			for (int y = job.sheet.y * times; y < (job.sheet.y + job.height) * times; y++)
			{
				const auto start = known.sharp.begin() + static_cast<size_t>(std::min(y, known.height * times - 1)) * width * times + job.sheet.x * times;
				sharp.insert(sharp.end(), start, start + job.width * times);
			}
			if (cut)
				CleanEdges(original, job.width, job.height, sharp);
			return true;
		}
	};

	void Work(std::string network, std::string folder)
	{
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
		static const bool log = std::getenv("PS2X_PERF_LOG") != nullptr;
		gsup::Upscaler upscaler;
		if (!upscaler.Open(network))
		{
			std::printf("[textures] the upscaler does not work here (%s); the original textures stay\n", network.c_str());
			return;
		}
		TextureStore hd, best, store, wanted; // made ahead, from the HD Collection and from the disc; made here; the originals of those made here, for the tool
		if (!folder.empty())
		{
			const std::string made = folder + "/../textures";
			best.Open(made, "", 0);
			std::error_code none;
			if (std::filesystem::is_directory(made + "_hd", none))
				hd.Open(made + "_hd", "", 0);
			store.Open(folder, network, 4ull << 30);
			wanted.Open(made + "/wanted", "", 256ull << 20);
		}
		Sheets sheets;
		int count = 0, known = 0, fromHd = 0;
		double ms = 0;
		std::unique_lock<std::mutex> lock(s_mutex);
		for (;;)
		{
			if (log && s_jobs.empty() && count + known)
			{
				std::printf("[textures] %d made sharper, %.1f ms each; %d from the folder, %d of the HD Collection\n", count, ms / std::max(count, 1), known, fromHd);
				std::fflush(stdout);
				count = known = fromHd = 0, ms = 0;
			}
			s_wake.wait(lock, [] { return s_stop || !s_jobs.empty(); });
			if (s_stop)
				return;
			Job job = std::move(s_jobs.front());
			s_jobs.pop_front();
			lock.unlock();
			const auto start = std::chrono::steady_clock::now();
			const std::vector<u32> original = std::move(job.pixels);
			std::vector<u32> sharp;
			const bool repainted = s_hd && !job.soft && hd.Load(original, job.width, job.height, sharp);
			fromHd += repainted;
			const bool ready = repainted || (!job.soft && (best.Load(original, job.width, job.height, sharp) || sheets.Load(best, job, original, sharp)));
			job.sheet = {};
			const bool stored = ready || (!job.soft && store.Load(original, job.width, job.height, sharp));
			if (!stored)
			{
				sharp = job.soft ? Enlarge(original, job.width, job.height, 4, job.wrap) :
				                   Sharpen(upscaler, original, job.width, job.height, job.wrap);
				ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			}
			(stored ? known : count)++;
			const bool keep = !stored && !job.soft, ask = !ready && !job.soft;
			const int width = job.width, height = job.height;
			if (log && job.soft)
				std::printf("[textures] sky %dx%d\n", width, height);
			job.pixels = sharp;
			u8 low = 255, high = 0;
			for (const u32 v : sharp)
				low = std::min(low, static_cast<u8>(v >> 24)), high = std::max(high, static_cast<u8>(v >> 24));
			job.alpha = {low, high};
			lock.lock();
			s_results.push_back(std::move(job));
			if (!ask)
				continue;
			lock.unlock();
			if (keep)
				store.Save(original, width, height, sharp);
			if (!wanted.Has(original, width, height))
				wanted.Save(original, width, height, original);
			lock.lock();
		}
	}

	std::vector<u32> Read(const GIFRegTEX0& TEX0, const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region,
		GSLocalMemory& mem, int width, int height)
	{
		const GSLocalMemory::psm_t& psm = GSLocalMemory::m_psm[TEX0.PSM];
		const GSVector4i rect(region.GetRect(width, height)), block(rect.ralign<Align_Outside>(psm.bs));
		const size_t row = static_cast<size_t>(block.width());
		static u32* buffer = nullptr; // aligned, as the function that reads needs it
		static size_t size = 0;
		if (size < row * block.height())
		{
			_aligned_free(buffer);
			size = row * block.height();
			buffer = static_cast<u32*>(_aligned_malloc(size * 4, 32));
		}
		psm.rtx(mem, mem.GetOffset(TEX0.TBP0, TEX0.TBW, TEX0.PSM), block, reinterpret_cast<u8*>(buffer), static_cast<int>(row * 4), TEXA);
		std::vector<u32> pixels(static_cast<size_t>(width) * height);
		for (int y = 0; y < height; y++)
			std::memcpy(&pixels[static_cast<size_t>(y) * width], buffer + (y + rect.top - block.top) * row + (rect.left - block.left), width * 4);
		return pixels;
	}

	void Forget(const Key& key)
	{
		const auto it = s_textures.find(key);
		if (it == s_textures.end())
			return;
		s_kept -= it->second.sharp.size() * 4;
		s_textures.erase(it);
	}

	void DropSending()
	{
		if (s_sending.texture && g_gs_device)
			g_gs_device->Recycle(s_sending.texture);
		s_sending.texture = nullptr;
	}

	bool Begin(const Key& key, const Texture& t)
	{
		const int times = t.sharp.size() == static_cast<size_t>(t.width) * t.height * 16 ? 4 : Times(t.width, t.height);
		const int width = t.width * times, height = t.height * times;
		if (t.sharp.size() != static_cast<size_t>(width) * height)
			return false;
		int levels = 1;
		while ((std::max(width, height) >> levels) > 4)
			levels++;
		s_sending = {key, g_gs_device->CreateTexture(width, height, levels, GSTexture::Format::Color), width, height, 0};
		return s_sending.texture != nullptr;
	}

	// Sends up to that many bytes; when the texture is whole it takes the place of the original.
	size_t Continue(size_t bytes)
	{
		const auto it = s_textures.find(s_sending.key);
		const GSTextureCache::HashCacheEntry* const entry = g_texture_cache->FindHashCacheEntry(s_sending.key);
		if (it == s_textures.end() || it->second.sharp.empty() || !entry || entry->is_replacement)
		{
			DropSending();
			return 0;
		}
		const int width = s_sending.width, row = width * 4;
		const int rows = std::min(s_sending.height - s_sending.done, std::max(16, static_cast<int>(bytes / row) & ~3));
		const u32* const pixels = it->second.sharp.data();
		s_sending.texture->Update(GSVector4i(0, s_sending.done, width, s_sending.done + rows),
			pixels + static_cast<size_t>(s_sending.done) * width, row);
		s_sending.done += rows;
		if (s_sending.done == s_sending.height)
		{
			g_texture_cache->InjectHashCacheTexture(s_sending.key, s_sending.texture, it->second.alpha);
			s_sending.texture = nullptr;
		}
		return static_cast<size_t>(rows) * row;
	}
}

void hdtextures::Enable(bool on)
{
	s_on = on;
}

void hdtextures::UseHdCollection(bool on)
{
	s_hd = on;
}

void hdtextures::Open(const std::string& network, const std::string& folder)
{
	Close();
	s_thread = std::thread(Work, network, folder);
}

void hdtextures::Close()
{
	if (s_thread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			s_stop = true;
		}
		s_wake.notify_all();
		s_thread.join();
	}
	s_stop = false;
	DropSending();
	s_jobs.clear(), s_results.clear(), s_textures.clear(), s_new.clear(), s_ready.clear();
	s_kept = 0;
}

void hdtextures::MarkSoft(const void* hashCacheEntry)
{
	for (const Key& key : s_new)
		if (g_texture_cache->FindHashCacheEntry(key) == hashCacheEntry)
			s_textures[key].soft = true;
}

void GSTextureReplacements::DumpTexture(const GSTextureCache::HashCacheKey& key, const GIFRegTEX0& TEX0,
	const GIFRegTEXA& TEXA, GSTextureCache::SourceRegion region, GSLocalMemory& mem, u32 level)
{
	const int width = region.HasX() ? region.GetWidth() : (1 << TEX0.TW);
	const int height = region.HasY() ? region.GetHeight() : (1 << TEX0.TH);
	if (level != 0 || (!s_on && !DumpFolder()) || std::min(width, height) < kSmallest || std::max(width, height) > kLargest)
		return;
	const auto [it, isNew] = s_textures.try_emplace(key);
	Texture& t = it->second;
	t.seen = s_field;
	if (!isNew)
	{
		if (!t.waiting)
			s_ready.push_back(key);
		return;
	}
	t.first = s_field;
	t.width = width, t.height = height;
	t.waiting = true;
	t.original = Read(TEX0, TEXA, region, mem, width, height);
	const int sheetWidth = 1 << TEX0.TW, sheetHeight = 1 << TEX0.TH;
	if (region.HasX() && region.HasY() && std::max(sheetWidth, sheetHeight) <= kLargest && region.GetMinX() >= 0 && region.GetMinY() >= 0 &&
		region.GetMaxX() <= sheetWidth && region.GetMaxY() <= sheetHeight)
	{
		t.sheet = {Read(TEX0, TEXA, GSTextureCache::SourceRegion(), mem, sheetWidth, sheetHeight), sheetWidth, sheetHeight,
			region.GetMinX(), region.GetMinY()};
	}
	s_new.push_back(key);
	if (!DumpFolder())
		return;
	char name[512];
	std::snprintf(name, sizeof(name), "%s/%016llx_%016llx_%dx%d_%x_%x.raw", DumpFolder(),
		static_cast<unsigned long long>(key.TEX0Hash), static_cast<unsigned long long>(key.CLUTHash), width, height,
		static_cast<u32>(TEX0.TBP0), static_cast<u32>(TEX0.PSM));
	if (std::FILE* f = std::fopen(name, "wb"))
	{
		std::fwrite(t.original.data(), 4, t.original.size(), f);
		std::fclose(f);
	}
}

void GSTextureReplacements::ProcessAsyncLoadedTextures() // each field
{
	s_field++;
	size_t kept = 0;
	for (const Key& key : s_new)
	{
		Texture& t = s_textures[key];
		if (s_field - t.first < kStillThere)
		{
			s_new[kept++] = key;
			continue;
		}
		const GSTextureCache::HashCacheEntry* const entry = g_texture_cache->FindHashCacheEntry(key);
		// The bars and numbers are sent to video memory again for each picture, so they are only seen again and again.
		if (!s_on || !entry || (entry->refcount == 0 && (t.seen == t.first || s_field - t.seen > 4)))
		{
			Forget(key);
			continue;
		}
		const auto tile = [](int v) { return (v & (v - 1)) == 0; };
		{
			std::lock_guard<std::mutex> lock(s_mutex);
			s_jobs.push_back({key, t.width, t.height, tile(t.width) && tile(t.height), t.soft, std::move(t.original), std::move(t.sheet)});
		}
		t.original = {}, t.sheet = {};
		s_wake.notify_one();
	}
	s_new.resize(kept);

	std::deque<Job> results;
	{
		std::unique_lock<std::mutex> lock(s_mutex, std::try_to_lock);
		if (lock.owns_lock())
			results.swap(s_results);
	}
	for (Job& job : results)
	{
		Texture& t = s_textures[job.key];
		t.sharp = std::move(job.pixels);
		t.alpha = job.alpha;
		s_kept += t.sharp.size() * 4;
		t.waiting = t.sharp.empty(); // failed: never again
		if (!t.waiting)
			s_ready.push_back(job.key);
	}

	size_t done = 0, sent = 0;
	while (sent < kPerField)
	{
		if (s_sending.texture)
		{
			sent += Continue(kPerField - sent);
			continue;
		}
		if (done == s_ready.size())
			break;
		const Key& key = s_ready[done++];
		const GSTextureCache::HashCacheEntry* const entry = g_texture_cache->FindHashCacheEntry(key);
		const auto it = s_textures.find(key);
		if (entry && !entry->is_replacement && it != s_textures.end())
			Begin(key, it->second);
	}
	s_ready.erase(s_ready.begin(), s_ready.begin() + done);

	while (s_kept > kKept && s_ready.empty())
	{
		auto oldest = s_textures.end();
		for (auto it = s_textures.begin(); it != s_textures.end(); ++it)
			if (!it->second.sharp.empty() && (oldest == s_textures.end() || it->second.seen < oldest->second.seen))
				oldest = it;
		if (oldest == s_textures.end())
			break;
		Forget(Key(oldest->first));
	}
}
