#include "gs_shader_warm.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace
{
using shaderwarm::Macros;

// In the lists "N entry name name ..." gives the names for the "V value value ..." lines below it.
struct Shader
{
	std::string entry;
	Macros macros;
};

std::mutex s_lock; // of the set and of the file
std::set<std::string> s_known;
std::string s_file, s_names;
std::vector<Shader> s_work;
std::atomic<size_t> s_next;
std::atomic<int> s_made, s_busy;
std::atomic<bool> s_stop;
std::vector<std::thread> s_threads;

std::string Text(const std::string& entry, const Macros& macros, bool names)
{
	std::string s = names ? "N " + entry : "V";
	for (const auto& [name, value] : macros)
		s += " " + (names ? name : value);
	return s;
}

std::string Key(const Shader& s)
{
	return Text(s.entry, s.macros, true) + Text(s.entry, s.macros, false);
}

void Read(std::istream& in, std::vector<Shader>& out)
{
	std::string line, word;
	Shader names;
	while (std::getline(in, line))
	{
		std::istringstream words(line);
		if (!(words >> word))
			continue;
		if (word == "N")
		{
			names = {};
			words >> names.entry;
			while (words >> word)
				names.macros.emplace_back(word, "");
		}
		else if (word == "V")
		{
			Shader s = names;
			for (auto& macro : s.macros)
				words >> macro.second;
			if (words && s_known.insert(Key(s)).second)
				out.push_back(std::move(s));
		}
	}
}

// Settings of a drawing that change together. The rest (blending, targets) is the last group.
constexpr int kGroups = 9;
int Group(const std::string& name)
{
	static const std::map<std::string, int> groups = {{"PS_FST", 0}, {"PS_WMS", 1}, {"PS_WMT", 1}, {"PS_ADJS", 1},
		{"PS_ADJT", 1}, {"PS_REGION_RECT", 1}, {"PS_TFX", 2}, {"PS_TCC", 3}, {"PS_ATST", 4}, {"PS_FOG", 5},
		{"PS_IIP", 6}, {"PS_LTF", 7}, {"PS_AUTOMATIC_LOD", 7}, {"PS_MANUAL_LOD", 7}, {"PS_ANISOTROPIC_FILTERING", 7}};
	const auto i = groups.find(name);
	return i == groups.end() ? kGroups - 1 : i->second;
}

// Each known shader with one group of its settings taken from another one.
void AddRelatives(std::vector<Shader>& work)
{
	const size_t count = work.size();
	std::array<std::set<Macros>, kGroups> seen;
	for (size_t i = 0; i < count; i++)
	{
		if (work[i].entry != "ps_main")
			continue;
		std::array<Macros, kGroups> parts;
		for (const auto& macro : work[i].macros)
			parts[Group(macro.first)].push_back(macro);
		for (int g = 0; g < kGroups; g++)
			seen[g].insert(parts[g]);
	}
	for (int g = 0; g < kGroups - 1; g++)
		for (size_t i = 0; i < count; i++)
		{
			if (work[i].entry != "ps_main")
				continue;
			for (const Macros& other : seen[g])
			{
				Shader s = work[i];
				size_t k = 0;
				for (auto& macro : s.macros)
					if (Group(macro.first) == g && k < other.size() && other[k].first == macro.first)
						macro.second = other[k++].second;
				if (s_known.insert(Key(s)).second)
					work.push_back(std::move(s));
			}
		}
}

void Work(const shaderwarm::Build& build)
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
	for (size_t i; !s_stop && (i = s_next++) < s_work.size();)
		s_made += build(s_work[i].entry.c_str(), s_work[i].macros);
}
} // namespace

void shaderwarm::Start(const std::string& known, const std::string& folder, Build build)
{
	Stop();
	s_known.clear();
	s_work.clear();
	s_names.clear();
	s_next = 0;
	s_made = 0;
	s_stop = false;
	std::istringstream in(known);
	Read(in, s_work);
	const size_t listed = s_work.size();
	if (folder.empty())
		return;
	s_file = folder + "/new_shaders.txt";
	if (std::FILE* f = std::fopen(s_file.c_str(), "rb"))
	{
		std::string text;
		char part[4096];
		for (size_t n; (n = std::fread(part, 1, sizeof(part), f)) > 0;)
			text.append(part, n);
		std::fclose(f);
		std::istringstream more(text);
		Read(more, s_work);
	}
	if (s_work.empty() || std::getenv("PS2X_NO_SHADER_WARM"))
		return;

	const std::set<std::string> written = s_known; // Seen() still writes down a relative when the game uses it
	const size_t used = s_work.size();
	AddRelatives(s_work);
	s_known = written;
	std::fprintf(stderr, "[shader] %zu known (%zu found here), %zu with relatives\n", used, used - listed, s_work.size());

	const int threads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 1, 8);
	s_busy = threads;
	for (int i = 0; i < threads; i++)
		s_threads.emplace_back([build, began = std::chrono::steady_clock::now()] {
			Work(build);
			if (--s_busy == 0 && s_made > 0)
				std::fprintf(stderr, "[shader] %d made ahead in %.1f s\n", s_made.load(),
					std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
		});
}

void shaderwarm::Seen(const char* entry, const Macros& macros)
{
	const std::string names = Text(entry, macros, true), values = Text(entry, macros, false);
	std::lock_guard lock(s_lock);
	if (s_file.empty() || !s_known.insert(names + values).second)
		return;
	if (std::FILE* f = std::fopen(s_file.c_str(), "a"))
	{
		if (names != s_names)
			std::fprintf(f, "%s\n", names.c_str());
		s_names = names;
		std::fprintf(f, "%s\n", values.c_str());
		std::fclose(f);
	}
}

void shaderwarm::Stop()
{
	s_stop = true;
	for (std::thread& t : s_threads)
		t.join();
	s_threads.clear();
}
