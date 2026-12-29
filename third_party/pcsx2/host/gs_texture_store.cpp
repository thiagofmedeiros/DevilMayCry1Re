#include "gs_texture_store.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <compressapi.h>

#pragma comment(lib, "cabinet.lib")

namespace fs = std::filesystem;

namespace
{
constexpr uint32_t kMagic = 0x34585448; // "HTX4"

struct Header
{
	uint32_t magic, width, height, pixels; // size of the original; how many pixels the sharp one has
};

uint64_t Hash(const void* data, size_t size, uint64_t h)
{
	const auto* p = static_cast<const uint8_t*>(data);
	for (; size >= 8; size -= 8, p += 8)
	{
		uint64_t v;
		std::memcpy(&v, p, 8);
		h = (h ^ v) * 0x9E3779B97F4A7C15ull;
		h ^= h >> 32;
	}
	for (; size; size--, p++)
		h = (h ^ *p) * 0x100000001B3ull;
	return h ^ (h >> 29);
}

// Each pixel as the difference to the one before it, byte by byte: packs better.
void ToDifferences(std::vector<uint32_t>& pixels)
{
	uint32_t before = 0;
	for (uint32_t& p : pixels)
	{
		const uint32_t v = p;
		p = ((v | 0x80808080) - (before & 0x7F7F7F7F)) ^ ((v ^ ~before) & 0x80808080);
		before = v;
	}
}

void FromDifferences(std::vector<uint32_t>& pixels)
{
	uint32_t before = 0;
	for (uint32_t& p : pixels)
		before = p = ((p & 0x7F7F7F7F) + (before & 0x7F7F7F7F)) ^ ((p ^ before) & 0x80808080);
}

struct Codec // for the one thread that uses it
{
	COMPRESSOR_HANDLE pack = nullptr;
	DECOMPRESSOR_HANDLE unpack = nullptr;
	Codec()
	{
		if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &pack))
			pack = nullptr;
		if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &unpack))
			unpack = nullptr;
	}
	~Codec()
	{
		if (pack)
			CloseCompressor(pack);
		if (unpack)
			CloseDecompressor(unpack);
	}
};

Codec& TheCodec()
{
	thread_local Codec codec;
	return codec;
}
} // namespace

void TextureStore::Open(const std::string& folder, const std::string& network, uint64_t limit)
{
	std::error_code error;
	fs::create_directories(folder, error);
	std::ifstream file(network, std::ios::binary);
	const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	m_version = Hash(bytes.data(), bytes.size(), kMagic);
	m_folder = fs::is_directory(folder, error) ? folder : std::string();

	struct Entry
	{
		fs::file_time_type time;
		uint64_t size;
		fs::path path;
	};
	std::vector<Entry> entries;
	uint64_t total = 0;
	for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
	{
		if (it->path().extension() != ".htx")
			continue;
		std::error_code ignored;
		entries.push_back({it->last_write_time(ignored), it->file_size(ignored), it->path()});
		total += entries.back().size;
	}
	if (!limit || total <= limit)
		return;
	std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
	for (size_t i = 0; i < entries.size() && total > limit / 4 * 3; i++)
		if (fs::remove(entries[i].path, error))
			total -= entries[i].size;
}

std::string TextureStore::Name(const std::vector<uint32_t>& original, int width, int height) const
{
	const uint64_t size = static_cast<uint64_t>(width) << 32 | static_cast<uint32_t>(height);
	const uint64_t a = Hash(original.data(), original.size() * 4, m_version ^ size);
	const uint64_t b = Hash(original.data(), original.size() * 4, ~a);
	char name[64];
	std::snprintf(name, sizeof(name), "/%016llx%016llx.htx", static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
	return m_folder + name;
}

bool TextureStore::Has(const std::vector<uint32_t>& original, int width, int height) const
{
	std::error_code error;
	return !m_folder.empty() && fs::exists(Name(original, width, height), error);
}

bool TextureStore::Load(const std::vector<uint32_t>& original, int width, int height, std::vector<uint32_t>& sharp) const
{
	if (m_folder.empty() || !TheCodec().unpack)
		return false;
	std::ifstream file(Name(original, width, height), std::ios::binary | std::ios::ate);
	const std::streamoff size = file ? static_cast<std::streamoff>(file.tellg()) : 0;
	Header head = {};
	if (size <= static_cast<std::streamoff>(sizeof(head)))
		return false;
	std::vector<char> packed(static_cast<size_t>(size) - sizeof(head));
	file.seekg(0);
	if (!file.read(reinterpret_cast<char*>(&head), sizeof(head)) ||
		!file.read(packed.data(), static_cast<std::streamsize>(packed.size())) || head.magic != kMagic ||
		head.width != static_cast<uint32_t>(width) || head.height != static_cast<uint32_t>(height) ||
		(head.pixels != original.size() * 16 && head.pixels != original.size() * 64))
		return false;
	std::vector<uint32_t> out(head.pixels);
	SIZE_T got = 0;
	if (!Decompress(TheCodec().unpack, packed.data(), packed.size(), out.data(), out.size() * 4, &got) || got != out.size() * 4)
		return false;
	FromDifferences(out);
	sharp = std::move(out);
	return true;
}

void TextureStore::Save(const std::vector<uint32_t>& original, int width, int height, const std::vector<uint32_t>& sharp) const
{
	if (m_folder.empty() || sharp.empty() || !TheCodec().pack)
		return;
	std::vector<uint32_t> data(sharp);
	ToDifferences(data);
	std::vector<char> packed(data.size() * 5 + 4096);
	SIZE_T size = 0;
	if (!Compress(TheCodec().pack, data.data(), data.size() * 4, packed.data(), packed.size(), &size))
		return;
	const Header head = {kMagic, static_cast<uint32_t>(width), static_cast<uint32_t>(height), static_cast<uint32_t>(sharp.size())};
	// Under another name until it is whole: the game may be closed at any moment.
	const std::string name = Name(original, width, height), part = name + ".part";
	bool good = false;
	{
		std::ofstream file(part, std::ios::binary | std::ios::trunc);
		file.write(reinterpret_cast<const char*>(&head), sizeof(head)).write(packed.data(), static_cast<std::streamsize>(size));
		file.close();
		good = !file.fail();
	}
	std::error_code error;
	if (good)
		fs::rename(part, name, error);
	if (!good || error)
		fs::remove(part, error);
}
