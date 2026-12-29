// Makes pictures 4 times as wide and high with a small neural network, in compute shaders on the graphics card.
//
// The network is SRVGGNetCompact (realesr-general-x4v3 of Real-ESRGAN, BSD 3-clause), as written by
// tools/make_texture_net.py. It runs on a device and a thread of its own, at a low priority, so the game does not
// wait for it.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace gsup
{
constexpr int kTimes = 4;

class Upscaler
{
public:
	Upscaler();
	~Upscaler();
	bool Open(const std::string& networkFile); // call it, and Run, from one thread
	// RGBA8 in, RGBA8 out (4 * width by 4 * height); empty when something failed.
	// wrap: the picture is a tile, so its opposite sides touch.
	std::vector<uint32_t> Run(const uint32_t* pixels, int width, int height, bool wrap);

private:
	struct Device;
	std::unique_ptr<Device> m;
	bool Pass(const std::vector<float>& input, int width, int height, bool keepRange, std::vector<uint32_t>& out);
};
} // namespace gsup
