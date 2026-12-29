// SPDX-License-Identifier: GPL-3.0+
// Subtitles drawn over the finished picture, at the resolution chosen for the display (see pcsx2gs::SetSubtitle).
#pragma once

#include <cstdint>
#include <string>

struct ID3D11Device1;
struct ID3D11DeviceContext1;

namespace subtitles
{
constexpr char kNotYet = '\5';
struct Line
{
	// '\n' starts a new row. '\1' to '\4' change the colour: white, red, green, blue. What follows kNotYet takes its
	// place but is not drawn, so that a text shown letter by letter does not move.
	std::string text;
	// Of the first letter, as parts of a 4:3 picture in the middle; negative: centred at the bottom.
	float left = -1.0f, top = -1.0f;
	bool more = false; // besides the message, of which there is only one
	bool Placed() const { return top >= 0.0f; }
	bool SamePlace(const Line& o) const { return left == o.left && top == o.top && more == o.more; }
	bool operator==(const Line&) const = default;
};
void Open(int outputHeight);
void Close();
void Set(Line line);
void Field(); // another field is being shown
// Onto the render target that is set.
void Draw(ID3D11Device1* device, ID3D11DeviceContext1* context, int width, int height);
void Blend(uint32_t* rgba, uint32_t width, uint32_t height);
} // namespace subtitles
