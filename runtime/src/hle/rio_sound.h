#pragma once
// Gangstar Rio: the game's finished mix (44.1 kHz, stereo) on its way to the speaker. The recordings of 2011 are dull and thin: a little more
// bass, less box, more air, a wider picture, the hall of tunnels, and a limiter so that shots and explosions do not crack.
// files/rio_sound: 0 = as in 2011, 1 = clear, 2 = more bass. Read by guest_gles.cpp together with the other settings.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace rio_sound {
inline std::atomic<int> mode{1};
inline std::atomic<float> hall{0.0f};   // 0 = open air, 1 = under a roof

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, x[2][2] = {}, y[2][2] = {};
    float operator()(int c, float in) {
        const float out = b0 * in + b1 * x[c][0] + b2 * x[c][1] - a1 * y[c][0] - a2 * y[c][1] + 1e-18f;
        x[c][1] = x[c][0]; x[c][0] = in; y[c][1] = y[c][0]; y[c][0] = out;
        return out;
    }
    void Set(double B0, double B1, double B2, double A0, double A1, double A2) {
        b0 = float(B0 / A0); b1 = float(B1 / A0); b2 = float(B2 / A0); a1 = float(A1 / A0); a2 = float(A2 / A0);
    }
    void Shelf(double hz, double db, bool high) {
        const double A = std::pow(10, db / 40), w = 2 * M_PI * hz / 44100, c = std::cos(w) * (high ? -1 : 1), al = std::sin(w) / 2 * std::sqrt(2.0), r = 2 * std::sqrt(A) * al, s = high ? -1 : 1;
        Set(A * ((A + 1) - (A - 1) * c + r), s * 2 * A * ((A - 1) - (A + 1) * c), A * ((A + 1) - (A - 1) * c - r), (A + 1) + (A - 1) * c + r, s * -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - r);
    }
    void Peak(double hz, double db, double q) {
        const double A = std::pow(10, db / 40), w = 2 * M_PI * hz / 44100, al = std::sin(w) / (2 * q), c = std::cos(w);
        Set(1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }
    void Low(double hz) { const double w = 2 * M_PI * hz / 44100, al = std::sin(w) / std::sqrt(2.0), c = std::cos(w); Set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al); }
};

class Master {
    Biquad rumble, bass, box, air;
    int set = -1, at = 0;
    float gain = 1, wet = 0, damp[4] = {};
    static constexpr int kLine[4] = {1931, 2473, 3049, 3697};      // 44 to 84 ms: a road tunnel
    std::vector<float> line[4];
    void Prepare(int m) {
        set = m;
        rumble.Low(30); bass.Shelf(105, m == 2 ? 6.5 : 3.0, false); box.Peak(380, -1.8, 0.9); air.Shelf(5500, m == 2 ? 2.5 : 3.0, true);
        for (int i = 0; i < 4; ++i) line[i].assign(kLine[i], 0.0f);
    }

public:
    void Run(const std::int16_t* in, std::int16_t* out, int frames) {
        const int m = mode.load(std::memory_order_relaxed);
        if (m != set) Prepare(m);
        const float hall_to = hall.load(std::memory_order_relaxed);
        for (int n = 0; n < frames; ++n) {
            float v[2];
            for (int c = 0; c < 2; ++c) v[c] = air(c, box(c, bass(c, rumble(c, in[n * 2 + c] / 32768.0f))));
            const float mid = (v[0] + v[1]) * 0.5f, side = (v[0] - v[1]) * 0.5f * 1.18f;
            v[0] = mid + side; v[1] = mid - side;
            wet += (hall_to - wet) * 0.00008f;                       // into and out of the tunnel within a quarter of a second
            float o[4], sum = 0;
            for (int i = 0; i < 4; ++i) { damp[i] += (line[i][at % kLine[i]] - damp[i]) * 0.34f; o[i] = damp[i]; sum += o[i]; }
            for (int i = 0; i < 4; ++i) line[i][at % kLine[i]] = (i & 1 ? v[1] : v[0]) * wet * 0.5f + (o[i] - sum * 0.5f) * 0.80f;   // Householder: rings evenly, dies away
            if (++at == 1931 * 2473) at = 0;                          // the longer two skip once every two minutes, unheard in a tail
            v[0] += (o[0] + o[2]) * 0.42f; v[1] += (o[1] + o[3]) * 0.42f;
            const float peak = std::max(std::fabs(v[0]), std::fabs(v[1])) * 1.12f;
            const float need = peak > 0.80f ? (0.80f + 0.17f * std::tanh((peak - 0.80f) / 0.17f)) / peak : 1.0f;   // soft knee, never above 0.97
            gain = need < gain ? need : gain + (1.0f - gain) * 0.00018f;
            if (gain > need) gain = need;
            for (int c = 0; c < 2; ++c) out[n * 2 + c] = static_cast<std::int16_t>(std::lrintf(std::clamp(v[c] * 1.12f * gain, -1.0f, 1.0f) * 32767.0f));
        }
    }
};

constexpr std::uint32_t kSpare = 4;   // room for this many more buffers in the queue than the game asked for
/** The buffer to play in place of the game's own: that one is left alone, the game may play it twice. */
inline const void* Finish(const void* data, std::uint32_t size) {
    static Master master;
    static std::vector<std::int16_t> ring[16];               // more than can wait in the speaker's queue (2 of the game + kSpare)
    static int next = 0;
    if (size % 4 != 0 || size > 65536) return data;
    std::vector<std::int16_t>& to = ring[next++ & 15];
    to.resize(std::max<std::size_t>(to.size(), size / 2));
    if (mode.load(std::memory_order_relaxed) == 0) { std::memcpy(to.data(), data, size); return to.data(); }
    master.Run(static_cast<const std::int16_t*>(data), to.data(), static_cast<int>(size / 4));
    return to.data();
}

/** For tests: files/rio_record with a number of seconds writes what goes to the speaker into files/rio_record.pcm (44.1 kHz, stereo, 16 bit) and forgets the wish. */
inline std::atomic<int> record{0};                       // seconds asked for
inline std::string record_path;                          // set before `record`
inline void Record(const void* data, std::uint32_t size) {   // the thread that hands the buffers over
    static std::vector<char>* kept = nullptr;
    static std::size_t want = 0;
    if (const int s = record.exchange(0); s > 0 && kept == nullptr) { want = static_cast<std::size_t>(std::min(s, 120)) * 176400; kept = new std::vector<char>; kept->reserve(want + 65536); }
    if (kept == nullptr) return;
    const char* p = static_cast<const char*>(data);
    kept->insert(kept->end(), p, p + size);
    if (kept->size() < want) return;
    std::thread([all = kept, path = record_path] {
        if (std::FILE* f = std::fopen((path + ".part").c_str(), "wb")) { std::fwrite(all->data(), 1, all->size(), f); std::fclose(f); std::rename((path + ".part").c_str(), path.c_str()); }
        delete all;
    }).detach();
    kept = nullptr;
}
/** How often the speaker had nothing left to play: `waiting` = buffers in its queue as the next one comes. Every 20 s a line for the log. */
struct Dry { int count = 0, dry = 0; float longest = 0; };
inline bool Watch(std::uint32_t waiting, Dry& out) {
    static Dry now; static auto last = std::chrono::steady_clock::now(), said = last;
    const auto t = std::chrono::steady_clock::now();
    const float gap = std::chrono::duration<float, std::milli>(t - last).count();
    last = t; ++now.count; if (waiting == 0) ++now.dry; now.longest = std::max(now.longest, gap);
    if (t - said < std::chrono::seconds(20)) return false;
    said = t; out = now; now = {}; return true;
}
}  // namespace rio_sound
