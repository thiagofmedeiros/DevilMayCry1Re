// SPDX-License-Identifier: GPL-3.0+
// Puts high resolution movie pictures in place of the PS2's own (see gs_movie.cpp).
#pragma once

#include <cstdint>

struct ID3D11Device;

namespace movie
{
void Ready(ID3D11Device* device);
void Close();
// Is there a picture for a movie buffer at this address (in blocks) and width (in 64 pixels)?
bool Replaces(uint32_t address, uint32_t bufferWidth);
// Draws that part of the picture of that buffer, in PS2 pixels, onto a target (ID3D11RenderTargetView) that is `scale` times larger.
void Paint(uint32_t address, void* target, int left, int top, int right, int bottom, float scale);
} // namespace movie
