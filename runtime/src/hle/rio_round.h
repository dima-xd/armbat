#pragma once
// Revival, phase 5: rounder vehicles (his wish of 28 Dec: "improved tires, improved models on every vehicle ... more polygons"). The models of 2011 have about 700 triangles for a body and
// 64 for a wheel, which is a ten-sided drum. Every triangle becomes four; the new corner in the middle of an edge is lifted off the straight line as the normals at its two ends say
// (the edge rule of PN triangles, Vlachos 2001). What is a sharp edge stays one, seen along itself it gets round too (the rim of a tyre). Nothing in the game's files changes.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>
namespace armbat::rio_round {
struct V3 { float x = 0, y = 0, z = 0; };
inline V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V3 operator*(V3 a, float k) { return {a.x * k, a.y * k, a.z * k}; }
inline float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline V3 Unit(V3 a) { const float l = std::sqrt(Dot(a, a)); return l > 1e-6f ? a * (1 / l) : V3{0, 0, 1}; }

struct Mesh {
    int stride = 0, place = 0, normal = 0;      // bytes from the start of a corner; both three floats
    std::vector<std::byte> corners;             // everything in a corner is floats
    std::vector<std::uint16_t> index;           // triangles
    int count() const { return stride > 0 ? static_cast<int>(corners.size()) / stride : 0; }
    V3 At(int i, int offset) const { V3 v; std::memcpy(&v, corners.data() + static_cast<std::size_t>(i) * stride + offset, 12); return v; }
};

// One round: four triangles for each. False when it would not fit into 16-bit numbers.
inline bool Round(Mesh& m) {
    const int n = m.count(), triangles = static_cast<int>(m.index.size()) / 3;
    if (n < 3 || triangles < 1) return false;
    V3 low = m.At(0, m.place), high = low;
    std::vector<V3> p(n), q(n);
    for (int i = 0; i < n; ++i) {
        p[i] = m.At(i, m.place); q[i] = Unit(m.At(i, m.normal));
        low = {std::min(low.x, p[i].x), std::min(low.y, p[i].y), std::min(low.z, p[i].z)};
        high = {std::max(high.x, p[i].x), std::max(high.y, p[i].y), std::max(high.z, p[i].z)};
    }
    const V3 size = high - low;
    const float step = std::max({size.x, size.y, size.z, 1e-3f}) / 16000.0f;
    // corners at the same place count as one, whatever their picture or normal
    std::vector<int> weld(n);
    {
        std::map<std::array<int, 3>, int> seen;
        for (int i = 0; i < n; ++i) {
            const std::array<int, 3> k{static_cast<int>(std::lround((p[i].x - low.x) / step)), static_cast<int>(std::lround((p[i].y - low.y) / step)), static_cast<int>(std::lround((p[i].z - low.z) / step))};
            weld[i] = seen.emplace(k, i).first->second;
        }
    }
    struct Side { V3 lift, a; };
    std::map<std::pair<int, int>, std::vector<Side>> edges;
    const auto key = [&](int a, int b) { const int x = weld[a], y = weld[b]; return x < y ? std::pair{x, y} : std::pair{y, x}; };
    for (int t = 0; t < triangles; ++t) {
        for (int k = 0; k < 3; ++k) {
            int a = m.index[3 * t + k], b = m.index[3 * t + (k + 1) % 3];
            if (a >= n || b >= n) return false;
            if (weld[a] == weld[b]) continue;
            if (weld[a] > weld[b]) std::swap(a, b);
            const V3 d = p[b] - p[a];
            Side side{(q[b] * Dot(d, q[b]) - q[a] * Dot(d, q[a])) * 0.125f, q[a]};
            if (Dot(q[a], q[b]) < 0.3f) side.a = {0, 0, 0};                     // turns too far to know: this edge stays straight
            edges[key(a, b)].push_back(side);
        }
    }
    std::map<std::pair<int, int>, V3> lift;
    for (const auto& [k, sides] : edges) {
        V3 sum;
        if (sides.size() >= 2) {                                                // an open edge (another part goes on there) stays as it is, or a gap would open
            std::vector<std::pair<V3, std::pair<V3, int>>> groups;             // sides that share a normal are one surface; two surfaces add up
            bool known = true;
            for (const Side& s : sides) {
                if (Dot(s.a, s.a) < 0.5f) { known = false; break; }
                auto g = std::find_if(groups.begin(), groups.end(), [&](const auto& x) { return Dot(x.first, s.a) > 0.7f; });
                if (g == groups.end()) groups.push_back({s.a, {s.lift, 1}}); else { g->second.first = g->second.first + s.lift; ++g->second.second; }
            }
            if (known) for (const auto& g : groups) sum = sum + g.second.first * (1.0f / g.second.second);
            const V3 d = p[k.second] - p[k.first];
            if (Dot(sum, sum) > 0.0625f * Dot(d, d)) sum = {};                  // more than a quarter of its length: a broken normal
        }
        lift[k] = sum;
    }
    const int floats = m.stride / 4;
    std::map<std::pair<int, int>, int> made;
    const auto middle = [&](int a, int b) {
        const auto pair = a < b ? std::pair{a, b} : std::pair{b, a};
        const auto found = made.find(pair);
        if (found != made.end()) return found->second;
        const int at = m.count();
        m.corners.resize(m.corners.size() + static_cast<std::size_t>(m.stride));
        const std::byte *x = m.corners.data() + static_cast<std::size_t>(a) * m.stride, *y = m.corners.data() + static_cast<std::size_t>(b) * m.stride;
        std::byte* z = m.corners.data() + static_cast<std::size_t>(at) * m.stride;
        for (int i = 0; i < floats; ++i) { float u, v; std::memcpy(&u, x + 4 * i, 4); std::memcpy(&v, y + 4 * i, 4); u = (u + v) * 0.5f; std::memcpy(z + 4 * i, &u, 4); }
        const auto up = lift.find(key(a, b));
        const V3 place = (p[a] + p[b]) * 0.5f + (up != lift.end() ? up->second : V3{}), normal = Unit(q[a] + q[b]);
        std::memcpy(z + m.place, &place, 12); std::memcpy(z + m.normal, &normal, 12);
        made[pair] = at;
        return at;
    };
    std::vector<std::uint16_t> index;
    index.reserve(static_cast<std::size_t>(triangles) * 12);
    for (int t = 0; t < triangles; ++t) {
        const int a = m.index[3 * t], b = m.index[3 * t + 1], c = m.index[3 * t + 2];
        const int ab = middle(a, b), bc = middle(b, c), ca = middle(c, a);
        if (m.count() > 65000) return false;
        for (const int i : {a, ab, ca, ab, b, bc, ca, bc, c, ab, bc, ca}) index.push_back(static_cast<std::uint16_t>(i));
    }
    m.index = std::move(index);
    return true;
}
}  // namespace armbat::rio_round
