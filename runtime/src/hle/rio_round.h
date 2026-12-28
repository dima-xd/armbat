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

// A corner is 32 bytes: place, normal, picture (3 + 3 + 2 floats).
struct Corner { V3 p, n; float u, v; };
static_assert(sizeof(Corner) == 32);

// What to do with a mesh, worked out once from its triangles and one state of its corners; doing it is then a matter of microseconds, so a body that the game bends and moves in its own
// memory every picture can be rounded every picture.
struct Plan {
    struct Ref { std::uint16_t a, b; float w; };            // the lift that the normals at a and b ask for, times w
    struct Edge { std::uint32_t first, count; };
    struct Mid { std::uint16_t a, b; std::int32_t edge; };
    int corners = 0;
    std::vector<Ref> refs;
    std::vector<Edge> edges;
    std::vector<Mid> mids;
    std::vector<std::uint16_t> index;
    int out() const { return corners + static_cast<int>(mids.size()); }
};
// Only as much as both ends agree on: a flat bumper that is round at its ends stays flat (the first try of 28 Dec made waves of it).
inline V3 Lift(const Corner& a, const Corner& b) {
    const V3 d = b.p - a.p;
    const float x = -Dot(d, a.n), y = Dot(d, b.n);
    if (x * y <= 0) return {};
    const float least = std::min(std::fabs(x), std::fabs(y));
    return (a.n + b.n) * ((x > 0 ? least : -least) * 0.125f);
}
inline bool Make(const Corner* c, int n, const std::uint16_t* index, int triangles, Plan& plan) {
    if (n < 3 || triangles < 1 || n + triangles * 3 > 65000 * 2) return false;
    V3 low = c[0].p, high = low;
    for (int i = 0; i < n; ++i) {
        const V3 p = c[i].p;
        low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)};
        high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)};
    }
    const V3 size = high - low;
    const float step = std::max({size.x, size.y, size.z, 1e-3f}) / 16000.0f;
    std::vector<int> weld(n);                               // corners at the same place count as one, whatever their picture or normal
    {
        std::map<std::array<int, 3>, int> seen;
        for (int i = 0; i < n; ++i) {
            const std::array<int, 3> k{static_cast<int>(std::lround((c[i].p.x - low.x) / step)), static_cast<int>(std::lround((c[i].p.y - low.y) / step)), static_cast<int>(std::lround((c[i].p.z - low.z) / step))};
            weld[i] = seen.emplace(k, i).first->second;
        }
    }
    std::map<std::pair<int, int>, std::vector<std::pair<int, int>>> sides;
    const auto key = [&](int a, int b) { const int x = weld[a], y = weld[b]; return x < y ? std::pair{x, y} : std::pair{y, x}; };
    for (int t = 0; t < triangles * 3; ++t) {
        int a = index[t], b = index[t % 3 == 2 ? t - 2 : t + 1];
        if (a >= n || b >= n) return false;
        if (weld[a] == weld[b]) continue;
        if (weld[a] > weld[b]) std::swap(a, b);
        sides[key(a, b)].push_back({a, b});
    }
    plan = {};
    plan.corners = n;
    std::map<std::pair<int, int>, int> number;
    for (const auto& [k, list] : sides) {
        const std::uint32_t first = static_cast<std::uint32_t>(plan.refs.size());
        bool good = list.size() >= 2;                       // an open edge (another part goes on there) stays as it is, or a gap would open
        for (const auto& s : list) good = good && Dot(c[s.first].n, c[s.second].n) > 0.3f;       // turns too far to know
        if (good) {
            std::vector<std::pair<V3, std::vector<std::pair<int, int>>>> groups;                // sides that share a normal are one surface; two surfaces add up
            for (const auto& s : list) {
                const V3 m = c[s.first].n;
                auto g = std::find_if(groups.begin(), groups.end(), [&](const auto& x) { return Dot(x.first, m) > 0.7f; });
                if (g == groups.end()) groups.push_back({m, {s}}); else g->second.push_back(s);
            }
            V3 sum;
            for (const auto& g : groups) for (const auto& s : g.second) {
                const float w = 1.0f / static_cast<float>(g.second.size());
                sum = sum + Lift(c[s.first], c[s.second]) * w;
                plan.refs.push_back({static_cast<std::uint16_t>(s.first), static_cast<std::uint16_t>(s.second), w});
            }
            const V3 d = c[k.second].p - c[k.first].p;
            // Something that lies on the body, a number plate or a badge, must not drown in the new curve (the plate of the Froggy did, 28 Dec): there the edge stays straight
            const float high2 = Dot(sum, sum), wide2 = 0.16f * Dot(d, d);
            if (high2 > 0.04f) {
                const float high = std::sqrt(high2);
                const V3 way = sum * (1 / high), m = (c[k.first].p + c[k.second].p) * 0.5f;
                for (int i = 0; i < n; ++i) {
                    const V3 q = c[i].p - m;
                    const float up = Dot(q, way);
                    if (up > 0.02f && up < high * 1.4f && Dot(q, q) - up * up < wide2 && weld[i] != k.first && weld[i] != k.second) { plan.refs.resize(first); break; }
                }
            }
            if (Dot(sum, sum) > 0.0625f * Dot(d, d)) plan.refs.resize(first);                    // more than a quarter of its length: a broken normal
        }
        number[k] = static_cast<int>(plan.edges.size());
        plan.edges.push_back({first, static_cast<std::uint32_t>(plan.refs.size()) - first});
    }
    std::map<std::pair<int, int>, int> made;
    const auto middle = [&](int a, int b) {
        const auto [at, fresh] = made.emplace(a < b ? std::pair{a, b} : std::pair{b, a}, n + static_cast<int>(plan.mids.size()));
        if (fresh) { const auto e = number.find(key(a, b)); plan.mids.push_back({static_cast<std::uint16_t>(a), static_cast<std::uint16_t>(b), e != number.end() ? e->second : -1}); }
        return at->second;
    };
    plan.index.reserve(static_cast<std::size_t>(triangles) * 12);
    for (int t = 0; t < triangles; ++t) {
        const int a = index[3 * t], b = index[3 * t + 1], d = index[3 * t + 2], ab = middle(a, b), bd = middle(b, d), da = middle(d, a);
        for (const int i : {a, ab, da, ab, b, bd, da, bd, d, ab, bd, da}) plan.index.push_back(static_cast<std::uint16_t>(i));
    }
    return plan.out() <= 65000;
}
// out: room for plan.out() corners; the first ones are the old ones.
inline void Apply(const Plan& plan, const Corner* in, Corner* out) {
    std::memcpy(out, in, static_cast<std::size_t>(plan.corners) * sizeof(Corner));
    static thread_local std::vector<V3> lift;
    lift.resize(plan.edges.size());
    for (std::size_t e = 0; e < plan.edges.size(); ++e) {
        V3 sum;
        for (std::uint32_t r = plan.edges[e].first, end = r + plan.edges[e].count; r < end; ++r) sum = sum + Lift(in[plan.refs[r].a], in[plan.refs[r].b]) * plan.refs[r].w;
        lift[e] = sum;
    }
    Corner* o = out + plan.corners;
    for (const Plan::Mid& m : plan.mids) {
        const Corner &a = in[m.a], &b = in[m.b];
        o->p = (a.p + b.p) * 0.5f;
        if (m.edge >= 0) o->p = o->p + lift[static_cast<std::size_t>(m.edge)];
        o->n = Unit(a.n + b.n);
        o->u = (a.u + b.u) * 0.5f; o->v = (a.v + b.v) * 0.5f;
        ++o;
    }
}
}  // namespace armbat::rio_round
