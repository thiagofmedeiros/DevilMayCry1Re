// Decodes an enlarged movie on the graphics card, a few pictures ahead of the game.
#pragma once

#include <string>

namespace dmc1::movieplayer
{
    void start(const std::string &file); // a path (UTF-8), or any other address FFmpeg can open
    void stop();
    bool playing();
    bool ready(); // the first pictures are there, or never will be
    // The game is about to show its picture number `index` (from 0). Returns a shared Direct3D 11 texture (NV12) with
    // the same picture, or the newest one before it; null: none is ready.
    void *picture(int index);
    void drawing(int index); // the graphics engine, which runs behind the game, has got to this one
}
