// mods/movies/movies.pack: the enlarged movies in one file, written by tools/upscale_videos.py. One after the other,
// each a head of 32 bytes ("DMC1MOV1", the name in 16 bytes, the size in 8) and then its .mp4, unchanged. A movie that
// was made again is added at the end: the last one of a name counts.
#pragma once

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace dmc1
{
    struct PackedMovie
    {
        uint64_t start, size;
    };

    inline std::map<std::string, PackedMovie> packedMovies(const std::filesystem::path &pack)
    {
        std::map<std::string, PackedMovie> movies;
        std::error_code ec;
        const uint64_t length = std::filesystem::file_size(pack, ec);
        if (ec)
            return movies;
        std::ifstream in(pack, std::ios::binary);
        char head[32];
        for (uint64_t at = 0; length - at >= sizeof(head);)
        {
            if (!in.seekg(static_cast<std::streamoff>(at)) || !in.read(head, sizeof(head)) || std::memcmp(head, "DMC1MOV1", 8) != 0)
                break; // one that is still being written has no mark yet
            uint64_t size;
            std::memcpy(&size, head + 24, 8);
            at += sizeof(head);
            if (size > length - at)
                break;
            movies[std::string(head + 8, strnlen(head + 8, 16))] = {at, size};
            at += size;
        }
        return movies;
    }
}
