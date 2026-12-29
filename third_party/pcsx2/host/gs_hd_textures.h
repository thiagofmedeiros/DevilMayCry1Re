#pragma once

#include <string>

namespace hdtextures
{
// The file for gsup::Upscaler; where results are kept between runs ("" = nowhere).
void Open(const std::string& network, const std::string& folder);
void Enable(bool on); // at any time, also before Open
void UseHdCollection(bool on); // the textures of tools/hd_textures.py before the others
void Close();
void MarkSoft(const void* hashCacheEntry); // a texture of the sky: enlarged smoothly, not by the network
} // namespace hdtextures
