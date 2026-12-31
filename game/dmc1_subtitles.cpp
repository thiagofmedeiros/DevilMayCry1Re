// Subtitles the disc leaves empty.
//
// A room file holds the text of its cutscenes: a count, then an offset and a size for each line. In some rooms the
// lines hold only the time they stay on the screen, and nothing is shown even with SUBTITLES ON (the whole office
// scene of the opening, the gate...). Some movies have speech and no text at all. Here is that text: when the game
// asks for an empty line it gets the one in our table, and in a movie the lines are shown at their time. With
// SUBTITLES OFF nothing changes.
//
// All messages, those of doors and items too, are drawn over the finished picture, with the same letters.
#include "game_overrides.h"
#include "ps2_runtime.h"
#include "../gs/gs_pcsx2.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps2_syscalls
{
    uint64_t GetCurrentVSyncTick(PS2Runtime *runtime);
}

namespace dmc1
{
    bool enlargedMovie(); // dmc1_movies.cpp

    constexpr uint32_t kMessageSet = 0x002DD3A0; // (type, line, stop the game)
    constexpr uint32_t kCutsceneLine = 3;
    constexpr uint32_t kOptions = 0x00753F00, kSubtitlesOn = 0x80000000;
    constexpr uint32_t kRoom = 0x00753EE0, kRoomTexts = 0x5C;
    constexpr uint32_t kText = 0x009A3764; // where the message being shown is read from; the start, then the position
    constexpr uint32_t kReturn = 0x009A376C;  // where the text goes on after a name put into it
    constexpr uint32_t kMessageState = 0x009A377D, kMessageOver = 4;
    constexpr uint32_t kCentred = 0x009A3784; // 0: a text that begins at a fixed place, on the item screens
    constexpr uint32_t kLeft = 0x009A375A, kTop = 0x009A375C; // that place, in a picture of 640 by 448
    constexpr uint32_t kItemKind = 0x009A3899, kItem = 0x009A389A, kNumbers = 0x009A389E;
    constexpr uint32_t kPrintMessage = 0x002DF080; // the other text, of the memory card screens, whole every frame
    constexpr uint32_t kPrintText = 0x00992F20, kPrintLeft = 0x0099C790, kPrintTop = 0x0099C792, kPrintNumbers = 0x0099C7A4;
    constexpr uint32_t kItemNames = 0x0052D710, kItemNameSize = 32;
    constexpr uint32_t kMaxText = 256;
    constexpr uint32_t kBuffer = 0x000C0000; // below 1 MB: the console's own part of the memory, which no game uses
    constexpr uint32_t kMessageTrans = 0x002DE910; // draws the message, each frame
    constexpr uint32_t kFadeTrans = 0x0015A760;    // draws the fade; during a movie only this one is called
    constexpr uint32_t kShown = 0x009A3770;        // the letters and codes on the screen: from, to
    constexpr uint32_t kStateFlags = 0x00753E68, kHidden = 0x100, kMessageTyping = 0, kMessageAsleep = 3;
    constexpr uint32_t kLetterWait = 0x009A3748; // frames since the last letter, then how many to wait
    constexpr uint32_t kDisplay = 0x00753E58, kMovieDisplay = 0x1000;
    constexpr double kTicksPerSecond = 60.0 / 1.001;

    static const struct { uint32_t room, line; const char *text; } kLines[] = {
#include "dmc1_subtitle_lines.inc"
    };
    static const struct { const char *movie; double from, until; const char *text; } kMovieLines[] = {
#include "dmc1_subtitle_movies.inc"
    };

    static PS2Runtime::RecompiledFunction origMessageSet = nullptr, origMessageTrans = nullptr, origFadeTrans = nullptr,
                                          origPrintMessage = nullptr;
    static std::string g_movie;         // the one being shown
    static uint64_t g_movieStart = 0;
    static bool g_cutsceneLine = false; // the message being shown goes with a voice

    static uint32_t word(const uint8_t *p)
    {
        uint32_t value;
        std::memcpy(&value, p, sizeof(value));
        return value;
    }

    static std::vector<uint8_t> encode(const char *text) // to the game's letters and codes
    {
        std::vector<uint8_t> out;
        bool quoted = false;
        const auto code = [&](int c) { out.push_back(0x7E); out.push_back(uint8_t(c)); };
        for (const char *p = text; *p; ++p)
        {
            const char c = *p;
            if (c >= '0' && c <= '9') out.push_back(uint8_t(c - '0'));
            else if (c >= 'A' && c <= 'Z') out.push_back(uint8_t(c - 'A' + 0x0E));
            else if (c >= 'a' && c <= 'z') out.push_back(uint8_t(c - 'a' + 0x28));
            else if (c == ' ') code(0x05);
            else if (c == '/') code(0x0C);
            else if (c == '"') code((quoted = !quoted) ? 0x12 : 0x13);
            else if (c == '|')
            {
                char *end;
                const unsigned long time = std::strtoul(p + 1, &end, 16);
                if (*end == '|')
                    ++end;
                code(*end ? 0x0D : 0x0E);
                out.push_back(uint8_t(time >> 8));
                out.push_back(uint8_t(time));
                p = end - 1;
            }
            else
            {
                constexpr char marks[] = "'.,:!?-";
                constexpr uint8_t glyphs[] = {0x0D, 0x43, 0x44, 0x45, 0x4A, 0x4B, 0x4F};
                if (const char *mark = std::strchr(marks, c))
                    out.push_back(glyphs[mark - marks]);
            }
        }
        return out;
    }

    // The message the game has just started reads our text instead of its own.
    static void show(uint8_t *rdram, const char *text)
    {
        std::vector<uint8_t> line = encode(text);
        line.resize(kMaxText);
        const uint32_t buffer = kBuffer;
        std::memcpy(rdram + buffer, line.data(), line.size());
        std::memcpy(rdram + kText, &buffer, 4);
        std::memcpy(rdram + kText + 4, &buffer, 4);
    }

    static uint32_t hashTexts(const uint8_t *data, size_t size) // 0 when it is not a table of texts
    {
        if (size < 4)
            return 0;
        const uint32_t count = word(data);
        if (!count || count > 256 || size < 4 + 8 * size_t(count))
            return 0;
        uint32_t hash = 0x811C9DC5;
        const auto add = [&](const uint8_t *p, size_t n) {
            while (n--)
                hash = (hash ^ *p++) * 0x01000193;
        };
        add(data, 4 + 8 * size_t(count));
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t offset = word(data + 4 + 8 * i), length = word(data + 8 + 8 * i);
            if (length > 0x1000 || offset > size || length > size - offset)
                return 0;
            add(data + offset, length);
        }
        return hash;
    }

    static void messageSetHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t type = getRegU32(ctx, 4), index = getRegU32(ctx, 5);
        origMessageSet(rdram, ctx, rt);
        g_cutsceneLine = type == kCutsceneLine;
        if (type != kCutsceneLine || !(word(rdram + kOptions) & kSubtitlesOn))
            return;
        const uint32_t texts = word(rdram + ((word(rdram + kRoom) + kRoomTexts) & 0x1FFFFFC)) & 0x1FFFFFF;
        const uint32_t room = hashTexts(rdram + texts, PS2_RAM_SIZE - texts);
        for (const auto &line : kLines)
            if (room && line.room == room && line.line == index)
                return show(rdram, line.text);
    }

    // The files of a movie have more letters after its name: the part, the costume, the language.
    void subtitleMovie(PS2Runtime *rt, const std::string &name) // empty: it has ended
    {
        g_movie = name;
        g_movieStart = ps2_syscalls::GetCurrentVSyncTick(rt);
    }

    static std::string g_text; // what is being decoded

    static void addLetter(uint8_t c)
    {
        constexpr char marks[] = "\"\"'\xDF.,:; `&!?()+-* ";
        constexpr uint8_t glyphs[] = {0x0B, 0x0C, 0x0D, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
                                      0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51};
        if (c <= 9) g_text += char('0' + c);
        else if (c >= 0x0E && c <= 0x27) g_text += char('A' + c - 0x0E);
        else if (c >= 0x28 && c <= 0x41) g_text += char('a' + c - 0x28);
        else if (c == 0x0A) g_text += "    "; // between two answers
        else if (const void *mark = std::memchr(glyphs, c, sizeof(glyphs)))
            g_text += marks[static_cast<const uint8_t *>(mark) - glyphs];
        else
        {
            static bool told[256] = {};
            if (!told[c])
                std::fprintf(stderr, "[dmc1] the letter %02x of a message is not known\n", c);
            told[c] = true;
        }
    }

    static bool addCode(uint8_t code, uint8_t value) // those that both the text and what is shown of it have
    {
        if (code == 0x05 || code == 0x06) g_text += ' ';
        else if (code == 0x0C) g_text += '\n';
        else if (code == 0x12 || code == 0x13) g_text += '"';
        else if (code == 0x09) g_text += value < 4 ? char('\1' + value) : '\1';
        else return false;
        return true;
    }

    static void addShown(const uint8_t *p, const uint8_t *end)
    {
        while (p < end)
        {
            const uint8_t c = *p++;
            if (c != 0x7E)
            {
                addLetter(c);
                continue;
            }
            // 0x0D and 0x0E, the pauses, come without their time: the game keeps it to itself
            const uint8_t code = p < end ? *p++ : 0;
            addCode(code, p < end ? *p : 0);
            p += code == 0x09;
        }
    }

    static uint32_t itemName(uint32_t kind, uint32_t item) // as Get_global_item_id (0x3C97F0)
    {
        constexpr uint8_t before[] = {0, 10, 12, 30, 30, 37, 46, 53, 53, 53};
        return kItemNames + kItemNameSize * (item + (kind < sizeof(before) ? before[kind] : 0));
    }

    // The rest of the page, which the game will show letter by letter.
    static void addRest(const uint8_t *rdram, uint32_t at, uint32_t back, uint32_t numbers = kNumbers)
    {
        const auto next = [&] { return rdram[at++ & 0x1FFFFFF]; };
        for (int left = 1024; left > 0; --left)
        {
            const uint8_t c = next();
            if (c != 0x7E)
            {
                addLetter(c);
                continue;
            }
            const uint8_t code = next();
            if (code == 0x0D || code == 0x0E)
                return;
            if (code == 0x07)
                at = back;
            else if (code == 0x08) // the name of an item
            {
                uint32_t kind = next(), item = next();
                if (kind == 0xFF)
                    kind = rdram[kItemKind], item = rdram[kItem];
                back = at;
                at = itemName(kind, item);
            }
            else if (code == 0x11) // a number
            {
                uint16_t number;
                std::memcpy(&number, rdram + numbers + 2 * next(), 2);
                g_text += std::to_string(number);
            }
            else if (code == 0x0B) // the answers
            {
                const int answers = next() >> 4;
                for (int i = 0; i < answers; ++i)
                {
                    if (i)
                        addLetter(0x0A);
                    for (uint8_t letter; (letter = next()) != 0x7E && --left > 0;)
                        addLetter(letter);
                    next();
                }
                return;
            }
            else if (addCode(code, rdram[at & 0x1FFFFFF]) ? code == 0x09 : code == 0x0A)
                ++at;
        }
    }

    // Without the spaces and empty rows that only move the game's own letters to their place.
    static std::string tidy(const std::string &text)
    {
        std::string out, before; // what goes in only if a letter follows
        bool rowEmpty = true;
        for (const char c : text)
        {
            if (c == '\n')
            {
                std::erase_if(before, [](char b) { return b == ' ' || b == '\n'; });
                if (!out.empty())
                    before += c;
                rowEmpty = true;
            }
            else if (c == ' ' && rowEmpty)
                continue;
            else if (c == ' ' || (c >= '\1' && c <= '\5'))
                before += c;
            else
            {
                out += before + c;
                before.clear();
                rowEmpty = false;
            }
        }
        return out;
    }

    static void place(const uint8_t *rdram, uint32_t leftAt, uint32_t topAt, bool more)
    {
        int16_t left, top;
        std::memcpy(&left, rdram + leftAt, 2);
        std::memcpy(&top, rdram + topAt, 2);
        gspcsx2::Subtitle(g_text.c_str(), left / 640.0f, top / 448.0f, more);
    }

    // The game says what is on the screen and for how long. It is drawn at the display's resolution, not with the
    // game's letters, which are 16 dots wide.
    static void messageTransHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        // The game waits about six frames for each letter of a sign or a door, which feels slow: one frame is enough.
        if (rdram[kMessageState] == kMessageTyping && !g_cutsceneLine)
            std::memset(rdram + kLetterWait, 0, 4);
        if (!gspcsx2::Enabled())
            return origMessageTrans(rdram, ctx, rt);
        const uint32_t from = word(rdram + kShown) & 0x1FFFFFF, to = word(rdram + kShown + 4) & 0x1FFFFFF;
        const uint8_t state = rdram[kMessageState];
        if (state == kMessageAsleep || state == kMessageOver || (word(rdram + kStateFlags) & kHidden) || to <= from ||
            to - from > 1024)
            return gspcsx2::Subtitle("");
        g_text.clear();
        addShown(rdram + from, rdram + to);
        if (state == kMessageTyping)
        {
            g_text += '\5';
            addRest(rdram, word(rdram + kText + 4), word(rdram + kReturn));
        }
        if (rdram[kCentred])
            return gspcsx2::Subtitle(tidy(g_text).c_str());
        place(rdram, kLeft, kTop, false);
    }

    static void printMessageHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t text = word(rdram + kPrintText);
        if (!gspcsx2::Enabled() || !text)
            return origPrintMessage(rdram, ctx, rt);
        g_text.clear();
        addRest(rdram, text, text, kPrintNumbers);
        place(rdram, kPrintLeft, kPrintTop, true);
    }

    static void fadeTransHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        origFadeTrans(rdram, ctx, rt);
        if (g_movie.empty() || !(word(rdram + kDisplay) & kMovieDisplay) || !(word(rdram + kOptions) & kSubtitlesOn))
            return;
        const double time = double(ps2_syscalls::GetCurrentVSyncTick(rt) - g_movieStart) / kTicksPerSecond;
        for (const auto &line : kMovieLines)
        {
            if (time < line.from || time >= line.until || g_movie.compare(0, std::strlen(line.movie), line.movie))
                continue;
            if (!std::strcmp(line.movie, "S1402B2U") && !enlargedMovie())
                continue; // the disc's own has the text in its picture
            std::string text = line.text[0] == '/' ? line.text + 1 : line.text;
            std::replace(text.begin(), text.end(), '/', '\n');
            return gspcsx2::Subtitle(text.c_str());
        }
        gspcsx2::Subtitle("");
    }

    void installSubtitles(PS2Runtime &runtime)
    {
        if (!(origMessageSet = runtime.lookupFunction(kMessageSet)) ||
            !(origMessageTrans = runtime.lookupFunction(kMessageTrans)) ||
            !(origPrintMessage = runtime.lookupFunction(kPrintMessage)) ||
            !(origFadeTrans = runtime.lookupFunction(kFadeTrans)))
            return;
        runtime.replaceFunction(kMessageSet, messageSetHook);
        runtime.replaceFunction(kMessageTrans, messageTransHook);
        runtime.replaceFunction(kPrintMessage, printMessageHook);
        runtime.replaceFunction(kFadeTrans, fadeTransHook);
    }
}
