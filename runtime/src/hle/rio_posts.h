#pragma once
// The shadows of lampposts, signs and trunks, sharp ("the shadow on a lamppost is kind of weird", his picture of 28 Dec 23:08). One dot of the light pictures is about 40 cm, so a post threw a
// smudge at its foot or nothing. The ground now works them out itself for the eight nearest, only where the light picture says that the sun falls (rioLit). Places: rio_poles.h.
#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
#include "rio_poles.h"
namespace armbat::rio_posts {
constexpr int kMost = 8;
// Posts that were hit (tools/agile, glPixelStorei 0x52490033 in every step while one lies: foot x y, which way x y, how far in radians). Their shadow goes down with them.
struct Down { float x = 0, y = 0, dx = 0, dy = 0, turn = 0; int age = 1000; };
inline Down down[10];
inline void Hit(const float* m) {
    Down* to = nullptr;
    for (Down& d : down) if (std::fabs(d.x - m[0]) < 1 && std::fabs(d.y - m[1]) < 1) to = &d;
    if (to == nullptr) for (Down& d : down) if (to == nullptr || d.age > to->age) to = &d;
    *to = {m[0], m[1], m[2], m[3], m[4], 0};
}
// out: kMost x (foot from the camera x y z, height; lean for each unit up x y, half width, how much of it is there yet). height 0 = no more. sun: as rio_umbrella::Fill left it.
inline void Fill(float* out, const float* cam, const float* sun, bool on) {
    for (Down& d : down) if (d.age < 1000) ++d.age;                                                // no word for a third of a second: it stands again
    std::fill(out, out + 8 * kMost, 0.0f);
    if (!on || !(sun[2] > 0.01f)) return;
    std::pair<float, int> near[kMost + 1];
    int n = 0;
    constexpr float kFar = 6500.0f;
    const auto* const end = std::end(rio_poles::kAll);
    const auto* p = std::lower_bound(std::begin(rio_poles::kAll), end, cam[0] - kFar, [](const rio_poles::Pole& a, float x) { return static_cast<float>(a.x) < x; });       // they stand in the order of x
    for (; p != end && static_cast<float>(p->x) < cam[0] + kFar; ++p) {
        // the middle of the shadow counts, not the foot
        const float up = 0.4f * static_cast<float>(p->up), x = static_cast<float>(p->x) - sun[0] * up - cam[0], y = static_cast<float>(p->y) - sun[1] * up - cam[1], q = x * x + y * y;
        if (q > kFar * kFar || std::fabs(static_cast<float>(p->z) - cam[2]) > 2500.0f) continue;
        int at = n <= kMost ? n++ : near[n - 1].first > q ? n - 1 : -1;
        if (at < 0) continue;
        while (at > 0 && near[at - 1].first > q) { near[at] = near[at - 1]; --at; }
        near[at] = {q, static_cast<int>(p - std::begin(rio_poles::kAll))};
    }
    const float last = n > kMost ? std::sqrt(near[kMost].first) : kFar;
    for (int i = 0; i < std::min(n, kMost); ++i) {
        const rio_poles::Pole& u = rio_poles::kAll[near[i].second];
        float* o = out + 8 * i;
        o[0] = static_cast<float>(u.x) - cam[0]; o[1] = static_cast<float>(u.y) - cam[1]; o[2] = static_cast<float>(u.z) - cam[2]; o[3] = u.up;
        o[4] = static_cast<float>(u.dx) / static_cast<float>(u.up); o[5] = static_cast<float>(u.dy) / static_cast<float>(u.up); o[6] = std::max(4.0f, static_cast<float>(u.wide));
        for (const Down& d : down) if (d.age < 30 && d.turn > 0 && std::fabs(d.x - static_cast<float>(u.x)) < 160 && std::fabs(d.y - static_cast<float>(u.y)) < 160) {
            const float c = std::max(0.02f, std::cos(d.turn)), t = std::sin(d.turn) / c;
            o[3] *= c; o[4] += d.dx * t; o[5] += d.dy * t;
        }
        o[7] = std::clamp((last - std::sqrt(near[i].first)) / (0.3f * last), 0.0f, 1.0f);           // the farthest come and go by and by
    }
}
// A spot is in the shadow when the way to the sun passes the post: seen from above it runs along s for each unit up, the post along its lean.
constexpr const char* kShader = R"(mediump float rioPosts() {
  mediump float dark = 0.0;
  highp vec3 s = rioAir[26].xyz;
  for (int i = 0; i < 8; i++) {
    highp vec4 a = rioAir[27 + 2 * i], b = rioAir[28 + 2 * i];
    if (a.w <= 0.0) break;
    highp float h = rioD.z - a.z;
    if (h < -260.0 || h > a.w) continue;
    highp vec2 d = rioD.xy - a.xy - b.xy * h, w = s.xy - b.xy;
    highp float q = dot(w, w) + 0.0001, y = -dot(d, w) / q;
    if (y < 3.0 || y > a.w - h) continue;
    highp float off = abs(d.x * w.y - d.y * w.x) / sqrt(q), soft = 1.0 + y * 0.007;
    if (off > b.z + soft || dot(d, d) < 2.6 * b.z * b.z) continue;
    dark = max(dark, smoothstep(b.z + soft, b.z - soft, off) * min(1.0, b.z / soft) * b.w * smoothstep(0.0, 30.0, a.w - h - y));
  }
  return 1.0 - dark * s.z * rioLit;
}
)";
}  // namespace armbat::rio_posts
