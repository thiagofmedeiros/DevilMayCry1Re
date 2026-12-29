#pragma once
// Compiling one shader takes 10 to 40 ms: a new effect in the middle of a fight made the picture wait for it.
// The shaders the game is known to use, and their near relatives, are therefore compiled at the start by idle
// processor cores. They stay in the shader cache on the disk, so this work is done only once.

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace shaderwarm
{
using Macros = std::vector<std::pair<std::string, std::string>>; // names and values, in the order of the compiler
using Build = std::function<bool(const char* entry, const Macros& macros)>; // false: it was there already

void Start(const std::string& known, const std::string& folder, Build build);
void Seen(const char* entry, const Macros& macros); // the game wants this one; new ones are written down
void Stop();
} // namespace shaderwarm
