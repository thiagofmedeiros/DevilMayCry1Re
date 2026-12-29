// Scenery close to the camera in the 16:9 picture.
//
// The VU leaves out every triangle with a corner behind the camera or far outside the screen. The game cuts such
// triangles of the scenery itself (Ck_scr_near_clip), but only in the rooms and for the parts where a hole would
// show in 4:3, and never a triangle with all three corners outside. At the sides of a 16:9 picture more holes are
// seen, so the cutting itself (Scr_parts_near_trans) is replaced by one that handles every triangle, in every room.
// It writes the same drawing commands to the same place as the game's.
//
// The game also leaves the cutting out where the camera is inside something that would block the view (a ceiling
// beam in the office cutscene). Such a thing shows its back. So triangles the game does not cut are added when
// their front is seen (a floor under the camera: a black hole in the original), or when what is seen of them lies
// entirely in the parts of the picture that 4:3 does not show.
#include "game_overrides.h"
#include "ps2_runtime.h"

#include <algorithm>
#include <cstring>

namespace dmc1
{
    constexpr uint32_t kScrNearClip = 0x00132B30, kPartsNearTrans = 0x00132F40;
    constexpr uint32_t kNearFlags = 0x00752060; // set by the game for each room, like the next one
    constexpr uint32_t kNearOn = 0x80000000;
    constexpr uint32_t kNearDepth = 0x00752066; // parts whose middle is further from the camera are left out
    constexpr uint32_t kOutput = 0x0057E0D0, kOutputSize = 0x17700; // two, for alternate frames
    constexpr uint32_t kCamera = 0x00752EC0, kLightSettings = 0x004FC7F0, kAmbient = 0x005ED0B0;
    constexpr uint32_t kMaxCorners = 9, kCornerSize = 0x30; // a triangle cut by six planes

    constexpr float kCentre = 2048.0f, kOriginalHalf = 192.0f; // the 4:3 part of the 512 pixels of the picture
    constexpr float kHalfHeight = 112.0f;

    static PS2Runtime::RecompiledFunction origScrNearClip = nullptr;
    static bool gameCuts = false; // what the game chose for this room
    static int32_t gameDepth = 0;

    struct Vec { float v[4]; };
    struct Matrix { Vec c[4]; };
    struct Corner { Vec clip, pos, colour, uv; };
    static_assert(sizeof(Corner) == 16 * sizeof(float));

    template <typename T> static T get(const uint8_t *rdram, uint32_t address)
    {
        T value;
        std::memcpy(&value, rdram + (address & 0x1FFFFFF), sizeof(T));
        return value;
    }
    template <typename T> static void put(uint8_t *rdram, uint32_t &address, const T &value)
    {
        std::memcpy(rdram + (address & 0x1FFFFFF), &value, sizeof(T));
        address += sizeof(T);
    }

    static Vec transform(const Matrix &m, const Vec &p)
    {
        Vec r;
        for (int i = 0; i < 4; ++i)
            r.v[i] = m.c[0].v[i] * p.v[0] + m.c[1].v[i] * p.v[1] + m.c[2].v[i] * p.v[2] + m.c[3].v[i] * p.v[3];
        return r;
    }

    static float inside(const Vec &p, int plane) // negative = outside
    {
        return (plane & 1) ? p.v[3] + p.v[plane >> 1] : p.v[3] - p.v[plane >> 1];
    }

    static uint8_t outsideOf(const Vec &p) // one bit for each plane
    {
        uint8_t planes = 0;
        for (int plane = 0; plane < 6; ++plane)
            planes |= (inside(p, plane) < 0.0f) << plane;
        return planes;
    }

    // Four point lights, like Calc_scr_light.
    struct Light
    {
        Matrix place, colour;
        Vec settings, ambient;

        Light(const uint8_t *rdram, uint32_t object)
            : place(get<Matrix>(rdram, object + 0xF0)), colour(get<Matrix>(rdram, object + 0xB0)),
              settings(get<Vec>(rdram, kLightSettings)), ambient(get<Vec>(rdram, kAmbient)) {}

        Vec at(const Vec &p, const Vec &normal, const uint8_t *own) const
        {
            float strength[4];
            for (int i = 0; i < 4; ++i)
            {
                const float x = place.c[0].v[i] - p.v[0], y = place.c[1].v[i] - p.v[1], z = place.c[2].v[i] - p.v[2];
                const float reach = (i < 3 ? settings.v[0] : 1.0f) - (x * x + y * y + z * z) * place.c[3].v[i];
                strength[i] = std::max(std::max(reach, 0.0f) * (x * normal.v[0] + y * normal.v[1] + z * normal.v[2]), 0.0f);
            }
            Vec r;
            for (int i = 0; i < 3; ++i)
            {
                float sum = ambient.v[i];
                for (int light = 0; light < 4; ++light)
                    sum += colour.c[light].v[i] * strength[light];
                r.v[i] = std::min(std::max(sum, 0.0f) * own[i] * settings.v[1], settings.v[3]);
            }
            r.v[3] = settings.v[2];
            return r;
        }
    };

    static int cut(Corner *corner, uint8_t planes) // three corners in, up to kMaxCorners out
    {
        int count = 3;
        Corner before[kMaxCorners];
        for (int plane = 0; plane < 6 && count; ++plane)
        {
            if (!(planes & (1 << plane)))
                continue;
            std::copy(corner, corner + count, before);
            const int had = count;
            count = 0;
            for (int i = 0; i < had; ++i)
            {
                const Corner &a = before[i], &b = before[(i + 1) % had];
                const float da = inside(a.clip, plane), db = inside(b.clip, plane);
                if (da >= 0.0f && count < (int)kMaxCorners)
                    corner[count++] = a;
                if ((da < 0.0f) != (db < 0.0f) && count < (int)kMaxCorners)
                {
                    // Always from the inside to the outside, so that triangles sharing an edge get the same point.
                    const Corner &in = da < 0.0f ? b : a, &out = da < 0.0f ? a : b;
                    const float most = std::max(da, db), t = most / (most - std::min(da, db));
                    float from[16], to[16];
                    std::memcpy(from, &in, sizeof(from));
                    std::memcpy(to, &out, sizeof(to));
                    for (int k = 0; k < 16; ++k)
                        to[k] = from[k] + (to[k] - from[k]) * t;
                    std::memcpy(&corner[count++], to, sizeof(to));
                }
            }
        }
        return count >= 3 ? count : 0;
    }

    static bool seenIn43(const Vec *corner, int count)
    {
        float left = kOriginalHalf, right = -kOriginalHalf;
        for (int i = 0; i < count; ++i)
        {
            const Vec &a = corner[i], &b = corner[(i + 1) % count];
            float ax = a.v[0] / a.v[3] - kCentre, ay = a.v[1] / a.v[3] - kCentre;
            float bx = b.v[0] / b.v[3] - kCentre, by = b.v[1] / b.v[3] - kCentre;
            if (ay > by)
                std::swap(ax, bx), std::swap(ay, by);
            if (by <= -kHalfHeight || ay >= kHalfHeight)
                continue; // above or below the picture
            const float slope = by > ay ? (bx - ax) / (by - ay) : 0.0f;
            const float top = ay < -kHalfHeight ? ax + (-kHalfHeight - ay) * slope : ax;
            const float bottom = by > kHalfHeight ? ax + (kHalfHeight - ay) * slope : bx;
            left = std::min({left, top, bottom});
            right = std::max({right, top, bottom});
        }
        return right > -kOriginalHalf && left < kOriginalHalf;
    }

    // Where the camera is, in the coordinates of the part: the point with x = y = w = 0.
    static Vec eyeOf(const Matrix &toClip)
    {
        const auto cross = [](const float *a, const float *b) {
            return Vec{{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0], 0.0f}};
        };
        float row[3][4];
        const int rows[3] = {0, 1, 3};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                row[r][c] = toClip.c[c].v[rows[r]];
        const Vec a = cross(row[1], row[2]), b = cross(row[2], row[0]), c = cross(row[0], row[1]);
        const float size = row[0][0] * a.v[0] + row[0][1] * a.v[1] + row[0][2] * a.v[2];
        Vec eye{{0.0f, 0.0f, 0.0f, 0.0f}}; // v[3] = 0: not known
        if (size == 0.0f)
            return eye;
        for (int i = 0; i < 3; ++i)
            eye.v[i] = -(a.v[i] * row[0][3] + b.v[i] * row[1][3] + c.v[i] * row[2][3]) / size;
        eye.v[3] = 1.0f;
        return eye;
    }

    static bool facing(const Vec &eye, const Vec &p, const Vec &normal)
    {
        return eye.v[3] != 0.0f && (eye.v[0] - p.v[0]) * normal.v[0] + (eye.v[1] - p.v[1]) * normal.v[1] +
                                           (eye.v[2] - p.v[2]) * normal.v[2] > 0.0f;
    }

    static uint32_t nearTriangles(uint8_t *rdram, uint32_t part, const uint32_t start, uint32_t frame)
    {
        const auto word = [rdram](uint32_t a) { return get<uint32_t>(rdram, a); };
        const uint32_t end = start - ((start & 0x1FFFFFF) - kOutput) % kOutputSize + kOutputSize - 0x10;
        uint32_t out = start + 0x40, lastTag = 0;

        const uint32_t object = word(part + 0x20);
        const Matrix toScreen = get<Matrix>(rdram, object + 0x70);
        const Matrix camera = get<Matrix>(rdram, word(kCamera) + 0x10), place = get<Matrix>(rdram, part + 0xB0);
        Matrix toClip;
        for (int i = 0; i < 4; ++i)
            toClip.c[i] = transform(camera, place.c[i]);
        const Vec eye = eyeOf(toClip);
        const Light light(rdram, object);
        const bool gamePart = gameCuts && get<int32_t>(rdram, part + 0xA4) <= gameDepth;

        uint32_t strip = word(part + 0x34), material = word(part + 0x30);
        for (uint32_t strips = get<uint8_t>(rdram, word(part + 0xA0)); strips; --strips, strip += 0xC0, material += 0x40)
        {
            const uint32_t data = strip + 4 * frame, points = word(data + 0x30), normals = word(data + 0x38);
            const uint32_t uvs = word(data + 0x40), colours = word(data + 0x58), count = word(strip + 0x28);
            const auto vector = [rdram](uint32_t from, uint32_t i) {
                Vec p{{0.0f, 0.0f, 0.0f, 1.0f}};
                std::memcpy(p.v, rdram + ((from + 12 * i) & 0x1FFFFFF), 12);
                return p;
            };
            bool started = false;
            Vec clip[3];
            uint8_t outside[3] = {};

            for (uint32_t i = 0; i < count; ++i)
            {
                clip[i % 3] = transform(toClip, vector(points, i));
                outside[i % 3] = outsideOf(clip[i % 3]);
                const uint8_t any = outside[0] | outside[1] | outside[2];
                if (i < 2 || !any || (outside[0] & outside[1] & outside[2]) || (get<uint8_t>(rdram, colours + 4 * i + 3) & 2))
                    continue;

                Corner corner[kMaxCorners];
                bool front = true;
                for (uint32_t k = 0; k < 3; ++k)
                {
                    const uint32_t n = i - 2 + k, uv = uvs + 4 * n;
                    corner[k].clip = clip[n % 3];
                    corner[k].pos = vector(points, n);
                    const Vec normal = vector(normals, n);
                    front = front && facing(eye, corner[k].pos, normal);
                    corner[k].colour = light.at(corner[k].pos, normal, rdram + ((colours + 4 * n) & 0x1FFFFFF));
                    corner[k].uv = {{get<uint16_t>(rdram, uv) / 4096.0f, get<uint16_t>(rdram, uv + 2) / 4096.0f, 1.0f, 0.0f}};
                }
                const int corners = cut(corner, any);
                if (!corners)
                    continue;
                Vec screen[kMaxCorners];
                for (int k = 0; k < corners; ++k)
                    screen[k] = transform(toScreen, corner[k].pos);
                const bool gameTriangle = gamePart && !(outside[0] && outside[1] && outside[2]);
                if (!gameTriangle && !front && seenIn43(screen, corners))
                    continue;
                if (out + 0x60 + corners * kCornerSize > end)
                    break;

                if (!started) // the texture
                {
                    started = true;
                    put<uint64_t>(rdram, out, 0x4000000000000001);
                    put<uint64_t>(rdram, out, 0xEEEE);
                    const uint32_t from[4] = {material + 0x10, material + 0x20, material + 0x30, strip + 0x08};
                    const uint64_t to[4] = {0x06, 0x34, 0x08, 0x06};
                    for (int k = 0; k < 4; ++k)
                    {
                        put(rdram, out, get<uint64_t>(rdram, from[k]));
                        put(rdram, out, to[k]);
                    }
                }
                lastTag = out;
                const uint64_t fan = (word(strip) & ~0x227u) | 5;
                put<uint64_t>(rdram, out, (fan << 47) | 0x3000400000000000 | (uint64_t)corners);
                put<uint64_t>(rdram, out, 0x412);
                for (int k = 0; k < corners; ++k)
                {
                    const Vec &s = screen[k];
                    const float q = 1.0f / s.v[3];
                    for (const float value : corner[k].uv.v)
                        put(rdram, out, value * q);
                    for (const float value : corner[k].colour.v)
                        put(rdram, out, (int32_t)value);
                    for (int axis = 0; axis < 3; ++axis)
                        put(rdram, out, (int32_t)(s.v[axis] * q * 16.0f));
                    put<uint32_t>(rdram, out, k < 2 ? 0x8000 : 0);
                }
            }
        }

        uint32_t head = start;
        if (!lastTag)
        {
            put<uint64_t>(rdram, head, 0);
            return start;
        }
        put(rdram, lastTag, get<uint64_t>(rdram, lastTag) | 0x8000);
        put<uint64_t>(rdram, head, ((uint64_t)(out & 0x0FFFFFFF) << 32) | 0x20000000 | ((out - start - 0x10) >> 4));
        put<uint64_t>(rdram, head, 0);
        put<uint64_t>(rdram, head, 0x2000000000000001);
        put<uint64_t>(rdram, head, 0xEE);
        put(rdram, head, get<uint64_t>(rdram, word(part + 0x30) + 0x10));
        put<uint64_t>(rdram, head, 0x14);
        put(rdram, head, get<uint64_t>(rdram, word(part + 0x24 + 4 * frame) + 0x10));
        put<uint64_t>(rdram, head, 0x47);
        return out;
    }

    // a0 = part, a1 = where its triangles go, a2 = frame (0 or 1); returns the end of the triangles.
    static void partsNearTransHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
    {
        const uint32_t start = getRegU32(ctx, 5);
        const bool room = ((start & 0x1FFFFFF) - kOutput) % kOutputSize < kOutputSize - 0x60;
        setReturnU32(ctx, room ? nearTriangles(rdram, getRegU32(ctx, 4), start, getRegU32(ctx, 6)) : start);
        ctx->pc = getRegU32(ctx, 31);
    }

    // The game's own choice is kept and put back. When the function is interrupted and goes on later, it only leaves
    // out the added parts of that frame.
    static void scrNearClipHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt)
    {
        const uint32_t flags = get<uint32_t>(rdram, kNearFlags);
        const uint16_t depth = get<uint16_t>(rdram, kNearDepth);
        gameCuts = (flags & kNearOn) != 0;
        gameDepth = depth;
        uint32_t to = kNearFlags;
        put(rdram, to, flags | kNearOn);
        put<uint16_t>(rdram, to = kNearDepth, 0x7FFF);
        origScrNearClip(rdram, ctx, rt);
        put(rdram, to = kNearFlags, flags);
        put(rdram, to = kNearDepth, depth);
    }

    void installNearClip(PS2Runtime &runtime)
    {
        if (!(origScrNearClip = runtime.lookupFunction(kScrNearClip)))
            return;
        runtime.replaceFunction(kScrNearClip, scrNearClipHook);
        runtime.replaceFunction(kPartsNearTrans, partsNearTransHook);
    }
}
