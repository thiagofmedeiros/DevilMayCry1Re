#pragma once
// PS2X_GPU_TIMES=1: GPU time and shaded fragments of the GS thread's work, by kind, every 5 seconds.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <vector>

class GpuTimer
{
public:
    static bool On()
    {
        static const bool on = std::getenv("PS2X_GPU_TIMES") != nullptr;
        return on;
    }

    template <class Load>
    bool Init(Load load)
    {
        gen = reinterpret_cast<decltype(gen)>(load("glGenQueries"));
        counter = reinterpret_cast<decltype(counter)>(load("glQueryCounter"));
        begin = reinterpret_cast<decltype(begin)>(load("glBeginQuery"));
        end = reinterpret_cast<decltype(end)>(load("glEndQuery"));
        get = reinterpret_cast<decltype(get)>(load("glGetQueryObjectui64v"));
        return gen && counter && begin && end && get;
    }

    void Begin(std::string key)
    {
        if (free.empty())
        {
            uint32_t q[3];
            gen(3, q);
            free.push_back({q[0], q[1], q[2]});
        }
        Span s;
        s.q = free.back();
        free.pop_back();
        s.key = std::move(key);
        counter(s.q.t0, 0x8E28);
        begin(0x82F4 /* FRAGMENT_SHADER_INVOCATIONS */, s.q.frags);
        open.push_back(std::move(s));
    }

    void End()
    {
        end(0x82F4);
        counter(open.back().q.t1, 0x8E28);
        while (open.size() > 1u)
        {
            uint64_t ready = 0;
            get(open.front().q.t1, 0x8867, &ready);
            if (!ready)
                break;
            uint64_t a = 0, b = 0, f = 0;
            get(open.front().q.t0, 0x8866, &a);
            get(open.front().q.t1, 0x8866, &b);
            get(open.front().q.frags, 0x8866, &f);
            Sum &s = sums[open.front().key];
            s.ms += static_cast<double>(b - a) * 1e-6;
            s.frags += f;
            ++s.count;
            free.push_back(open.front().q);
            open.pop_front();
        }
        const auto now = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(now - last).count();
        if (sec < 5.0)
            return;
        last = now;
        std::vector<std::pair<std::string, Sum>> v(sums.begin(), sums.end());
        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y) { return x.second.ms > y.second.ms; });
        double total = 0.0, frags = 0.0;
        for (const auto &e : v)
        {
            total += e.second.ms;
            frags += static_cast<double>(e.second.frags);
        }
        std::fprintf(stderr, "\n[gputime] tick=%d busy=%.0f ms/s fragments=%.0f M/s\n", tick, total / sec, frags / sec * 1e-6);
        for (size_t i = 0; i < v.size() && i < 14u; ++i)
            std::fprintf(stderr, "[gputime]   %6.1f ms/s %7.1f Mfrag/s %6.0f/s %s\n", v[i].second.ms / sec,
                         static_cast<double>(v[i].second.frags) / sec * 1e-6, static_cast<double>(v[i].second.count) / sec, v[i].first.c_str());
        sums.clear();
    }

    int tick = 0;

private:
    struct Queries { uint32_t t0, t1, frags; };
    struct Span { Queries q{}; std::string key; };
    struct Sum { double ms = 0.0; uint64_t frags = 0, count = 0; };
    void(__stdcall *gen)(int, uint32_t *) = nullptr;
    void(__stdcall *counter)(uint32_t, uint32_t) = nullptr;
    void(__stdcall *begin)(uint32_t, uint32_t) = nullptr;
    void(__stdcall *end)(uint32_t) = nullptr;
    void(__stdcall *get)(uint32_t, uint32_t, uint64_t *) = nullptr;
    std::vector<Queries> free;
    std::deque<Span> open;
    std::map<std::string, Sum> sums;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
