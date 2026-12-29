#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The textures made by the upscaler, kept in a folder: a room seen in an earlier run is sharp at once.
// Each file is named after the original picture. When the folder is over its limit the oldest files go.
class TextureStore
{
public:
	// The network's file gives the version: another network, other files. Without one the files are those of
	// tools/make_textures.py. The limit is in bytes; 0: none.
	void Open(const std::string& folder, const std::string& network, uint64_t limit);
	bool Load(const std::vector<uint32_t>& original, int width, int height, std::vector<uint32_t>& sharp) const;
	bool Has(const std::vector<uint32_t>& original, int width, int height) const;
	void Save(const std::vector<uint32_t>& original, int width, int height, const std::vector<uint32_t>& sharp) const;

private:
	std::string Name(const std::vector<uint32_t>& original, int width, int height) const;
	std::string m_folder;
	uint64_t m_version = 0;
};
