#pragma once
// Revival: lamps, grilles and air intakes as real parts instead of paint on a flat body. Where they are on the cars' pictures, and how deep every spot of them lies, stands in files/rio_parts.bin
// (tools/car_parts.py). Every triangle that reaches into such an outline is cut along it; what is inside gets a net of its own whose corners go in or out, and a wall along the outline.
// Works on what rio_round.h leaves. Worked out once from the triangles and their places on the picture; doing it again for a body the game has moved is a sum over three corners for each new one.
#include <cstdio>
#include <string>
#include "rio_round.h"
namespace armbat::rio_parts {
using rio_round::Corner; using rio_round::V3; using rio_round::Dot; using rio_round::Unit;
inline V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
struct P2 { float u, v; };
struct Region {
    int sheet = 0, glass = 0;                    // glass = keeps the shine of the surface (a lamp behind its glass); otherwise the light falls on the shape itself
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;        // the box round it on the picture, 0..1
    int nu = 0, nv = 0;                          // spots of the net across and down
    std::vector<P2> edge;                        // the outline, always turning the same way (positive area)
    std::vector<std::int8_t> depth;              // for every spot, 1/16 of a pixel of the picture; in = positive
};
struct Set {
    std::vector<Region> all;
    float pixel = 1.0f / 2048;                   // what depths are counted in
    bool Read(const char* path) {                // "RIOP", n; each: sheet, glass, nu, nv, outline corners (i32), box (4 f32), outline (2 f32 each), depths (nu * nv bytes, filled up to 4)
        std::FILE* const f = std::fopen(path, "rb");
        if (f == nullptr) return false;
        std::vector<char> d; char b[8192]; std::size_t k;
        while ((k = std::fread(b, 1, sizeof b, f)) > 0 && d.size() < (8u << 20)) d.insert(d.end(), b, b + k);
        std::fclose(f);
        std::uint32_t n = 0; std::size_t at = 8;
        if (d.size() < 8 || std::memcmp(d.data(), "RIOP", 4) != 0) return false;
        std::memcpy(&n, d.data() + 4, 4);
        for (std::uint32_t i = 0; i < n && n < 1000; ++i) {
            std::int32_t h[5]; Region r;
            if (at + 36 > d.size()) break;
            std::memcpy(h, d.data() + at, 20); std::memcpy(&r.u0, d.data() + at + 20, 16); at += 36;
            if (h[2] < 2 || h[3] < 2 || h[2] > 400 || h[3] > 400 || h[4] < 3 || h[4] > 100) break;
            const std::size_t e = static_cast<std::size_t>(h[4]) * 8, m = static_cast<std::size_t>(h[2]) * static_cast<std::size_t>(h[3]);
            if (at + e + m > d.size() || !(r.u1 > r.u0) || !(r.v1 > r.v0)) break;
            r.sheet = h[0]; r.glass = h[1]; r.nu = h[2]; r.nv = h[3];
            r.edge.resize(static_cast<std::size_t>(h[4])); std::memcpy(r.edge.data(), d.data() + at, e); at += e;
            r.depth.resize(m); std::memcpy(r.depth.data(), d.data() + at, m); at += (m + 3) & ~std::size_t{3};
            all.push_back(std::move(r));
        }
        if (all.size() != n) all.clear();
        return !all.empty();
    }
};
struct Plan {
    struct New { std::uint16_t a, b, c, ga, gb, gc; float wb, wc, in; std::uint8_t kind; };   // place = a + wb (b - a) + wc (c - a), then in along the normal. kind 0 = on the surface, 1 = glass, 2 = the shape's own light, 3 = wall
    int corners = 0, first = 0;                  // first = where in the numbers the shapes with their own light begin
    std::vector<New> add;
    // Corners at the same place count as one for the way in (ga, gb, gc): where the body has a hard edge each side has its own normal, and the net tore open there.
    std::vector<std::uint32_t> group; std::vector<std::uint16_t> same;       // group k = same[group[k]] .. same[group[k + 1]]
    std::vector<std::uint16_t> index;
    int out() const { return corners + static_cast<int>(add.size()); }
};
struct Point { P2 p; float wb, wc; };            // a spot in a triangle
using Poly = std::vector<Point>;
inline Point Between(const Point& a, const Point& b, float t) { return {{a.p.u + (b.p.u - a.p.u) * t, a.p.v + (b.p.v - a.p.v) * t}, a.wb + (b.wb - a.wb) * t, a.wc + (b.wc - a.wc) * t}; }
// Cuts along n.u * u + n.v * v = d. Both sides of a shared edge must find the very same corner, so an edge is always walked from its smaller end.
inline void Split(const Poly& in, float nu, float nv, float d, Poly* keep, Poly* rest) {
    keep->clear(); if (rest) rest->clear();
    const std::size_t n = in.size();
    constexpr float kNear = 1e-7f;
    for (std::size_t i = 0; i < n; ++i) {
        const Point &a = in[i], &b = in[(i + 1) % n];
        const float x = nu * a.p.u + nv * a.p.v - d, y = nu * b.p.u + nv * b.p.v - d;
        if (x >= -kNear) keep->push_back(a);
        if (rest && x <= kNear) rest->push_back(a);
        if ((x > kNear && y < -kNear) || (x < -kNear && y > kNear)) {
            const bool turn = b.p.u < a.p.u || (b.p.u == a.p.u && b.p.v < a.p.v);
            const Point m = turn ? Between(b, a, y / (y - x)) : Between(a, b, x / (x - y));
            keep->push_back(m); if (rest) rest->push_back(m);
        }
    }
    if (keep->size() < 3) keep->clear();
    if (rest && rest->size() < 3) rest->clear();
}
inline float Area(const Poly& p) { float s = 0; for (std::size_t i = 1; i + 1 < p.size(); ++i) s += (p[i].p.u - p[0].p.u) * (p[i + 1].p.v - p[0].p.v) - (p[i + 1].p.u - p[0].p.u) * (p[i].p.v - p[0].p.v); return s * 0.5f; }
// The outline as convex pieces (triangles, ears cut off).
inline std::vector<std::array<int, 3>> Ears(const std::vector<P2>& e) {
    std::vector<int> left; for (int i = 0; i < static_cast<int>(e.size()); ++i) left.push_back(i);
    std::vector<std::array<int, 3>> out;
    const auto side = [&](P2 a, P2 b, P2 c) { return (b.u - a.u) * (c.v - a.v) - (c.u - a.u) * (b.v - a.v); };
    for (int guard = 0; left.size() > 3 && guard < 10000; ++guard) {
        const std::size_t n = left.size(), i = static_cast<std::size_t>(guard) % n;
        const P2 a = e[left[i]], b = e[left[(i + 1) % n]], c = e[left[(i + 2) % n]];
        if (side(a, b, c) <= 0) continue;
        bool free = true;
        for (const int k : left) if (k != left[i] && k != left[(i + 1) % n] && k != left[(i + 2) % n] && side(a, b, e[k]) >= 0 && side(b, c, e[k]) >= 0 && side(c, a, e[k]) >= 0) { free = false; break; }
        if (!free) continue;
        out.push_back({left[i], left[(i + 1) % n], left[(i + 2) % n]});
        left.erase(left.begin() + static_cast<std::ptrdiff_t>((i + 1) % n));
    }
    if (left.size() == 3) out.push_back({left[0], left[1], left[2]});
    return out;
}
inline float Depth(const Region& r, P2 p) {
    const float x = std::clamp((p.u - r.u0) / (r.u1 - r.u0), 0.0f, 1.0f) * static_cast<float>(r.nu - 1), y = std::clamp((p.v - r.v0) / (r.v1 - r.v0), 0.0f, 1.0f) * static_cast<float>(r.nv - 1);
    const int i = std::min(static_cast<int>(x), r.nu - 2), j = std::min(static_cast<int>(y), r.nv - 2);
    const float s = x - static_cast<float>(i), t = y - static_cast<float>(j);
    const auto at = [&](int a, int b) { return static_cast<float>(r.depth[static_cast<std::size_t>(b * r.nu + a)]); };
    return ((at(i, j) * (1 - s) + at(i + 1, j) * s) * (1 - t) + (at(i, j + 1) * (1 - s) + at(i + 1, j + 1) * s) * t) / 16.0f;
}
// false = nothing of this picture's parts is on these triangles.
inline bool Make(const Corner* c, int n, const std::uint16_t* index, int triangles, const Set& set, int sheet, Plan& plan) {
    plan = {}; plan.corners = n;
    std::vector<std::uint16_t> shaped;                       // triangles with a light of their own go last
    std::map<std::array<std::int64_t, 3>, std::vector<int>> seen;         // spots by place on the picture, place in the world, kind
    V3 low = c[0].p, high = low;
    for (int i = 0; i < n; ++i) { const V3 p = c[i].p; low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)}; high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)}; }
    const float grain = 4096.0f / std::max({high.x - low.x, high.y - low.y, high.z - low.z, 1e-3f});
    bool good = true, any = false;
    std::vector<std::pair<const Region*, std::vector<std::array<int, 3>>>> mine;
    for (const Region& r : set.all) if (r.sheet == sheet) mine.push_back({&r, Ears(r.edge)});
    std::vector<int> number(static_cast<std::size_t>(n), 0);
    {
        std::map<std::array<std::int64_t, 3>, std::vector<std::uint16_t>> places;
        const auto place = [&](V3 q) { return std::array<std::int64_t, 3>{std::llround((q.x - low.x) * grain), std::llround((q.y - low.y) * grain), std::llround((q.z - low.z) * grain)}; };
        for (int i = 0; i < n; ++i) places[place(c[i].p)].push_back(static_cast<std::uint16_t>(i));
        plan.group.push_back(0);
        for (const auto& [k, list] : places) {
            // the two sides of a thin sheet share their places too and look away from each other: only what looks the same way half and half
            for (std::size_t left = 0; left < list.size(); ++left) {
                if (number[list[left]] != 0) continue;
                for (const std::uint16_t q : list) if (number[q] == 0 && Dot(c[q].n, c[list[left]].n) > 0.1f) { plan.same.push_back(q); number[q] = static_cast<int>(plan.group.size()); }
                if (number[list[left]] == 0) { plan.same.push_back(list[left]); number[list[left]] = static_cast<int>(plan.group.size()); }
                plan.group.push_back(static_cast<std::uint32_t>(plan.same.size()));
            }
        }
    }
    std::vector<std::pair<double, double>> scale(mine.size());       // how long a pixel is in the world, one length for the whole part
    for (int t = 0; t < triangles; ++t) {
        const Corner &A = c[index[3 * t]], &B = c[index[3 * t + 1]], &C = c[index[3 * t + 2]];
        const V3 x = Cross(B.p - A.p, C.p - A.p); const float wide = 0.5f * std::sqrt(Dot(x, x)), flat = 0.5f * std::fabs((B.u - A.u) * (C.v - A.v) - (C.u - A.u) * (B.v - A.v)), u = (A.u + B.u + C.u) / 3, v = (A.v + B.v + C.v) / 3;
        if (flat < 1e-10f) continue;
        for (std::size_t k = 0; k < mine.size(); ++k) { const Region& r = *mine[k].first; const float du = (r.u1 - r.u0) * 0.5f, dv = (r.v1 - r.v0) * 0.5f; if (u > r.u0 - du && u < r.u1 + du && v > r.v0 - dv && v < r.v1 + dv) { scale[k].first += wide; scale[k].second += flat; } }
    }
    for (int t = 0; t < triangles; ++t) {
        const int v[3] = {index[3 * t], index[3 * t + 1], index[3 * t + 2]};
        const Corner &A = c[v[0]], &B = c[v[1]], &C = c[v[2]];
        const float u0 = std::min({A.u, B.u, C.u}), u1 = std::max({A.u, B.u, C.u}), v0 = std::min({A.v, B.v, C.v}), v1 = std::max({A.v, B.v, C.v});
        const Poly whole{{{A.u, A.v}, 0, 0}, {{B.u, B.v}, 1, 0}, {{C.u, C.v}, 0, 1}};
        const float turn = Area(whole);
        std::vector<Poly> outside{whole};
        bool cut = false;
        // How long a pixel is here in the world, and how one step across the picture runs in it
        const V3 ab = B.p - A.p, ac = C.p - A.p;
        const float flat = std::fabs(turn), wide = 0.5f * std::sqrt(Dot(Cross(ab, ac), Cross(ab, ac)));
        const auto spot = [&](const Point& p, float in, int kind) -> int {
            if (kind == 0) { if (p.wb < 1e-6f && p.wc < 1e-6f) return v[0]; if (p.wb > 1 - 1e-6f) return v[1]; if (p.wc > 1 - 1e-6f) return v[2]; }
            const V3 at = A.p + ab * p.wb + ac * p.wc;
            const std::array<std::int64_t, 3> cell{std::llround(p.p.u * 65536.0f), std::llround(p.p.v * 65536.0f), kind};
            // the same spot reached from two sides differs in the last digit: look next door as well, or the net has hair cracks
            for (int x = -1; x <= 1; ++x) for (int y = -1; y <= 1; ++y) {
                const auto f = seen.find({cell[0] + x, cell[1] + y, kind});
                if (f == seen.end()) continue;
                for (const int q : f->second) {
                    const Plan::New& w = plan.add[static_cast<std::size_t>(q - n)];
                    const V3 d = c[w.a].p + (c[w.b].p - c[w.a].p) * w.wb + (c[w.c].p - c[w.a].p) * w.wc - at;
                    if (Dot(d, d) * grain * grain < 1.0f && std::fabs(w.in - in) * grain < 1.0f) return q;
                }
            }
            const int made = n + static_cast<int>(plan.add.size());
            seen[cell].push_back(made);
            plan.add.push_back({static_cast<std::uint16_t>(v[0]), static_cast<std::uint16_t>(v[1]), static_cast<std::uint16_t>(v[2]), static_cast<std::uint16_t>(number[static_cast<std::size_t>(v[0])] - 1), static_cast<std::uint16_t>(number[static_cast<std::size_t>(v[1])] - 1), static_cast<std::uint16_t>(number[static_cast<std::size_t>(v[2])] - 1), p.wb, p.wc, in, static_cast<std::uint8_t>(kind)});
            return made;
        };
        const auto fan = [&](const std::vector<int>& k, std::vector<std::uint16_t>& to) {
            for (std::size_t i = 1; i + 1 < k.size(); ++i) if (k[0] != k[i] && k[i] != k[i + 1] && k[0] != k[i + 1]) for (const int q : {k[0], k[i], k[i + 1]}) { if (q > 65000) good = false; to.push_back(static_cast<std::uint16_t>(q)); }
        };
        if (flat > 1e-10f && wide > 1e-6f) for (std::size_t part = 0; part < mine.size(); ++part) {
            const Region& r = *mine[part].first; const auto& ears = mine[part].second;
            if (u1 <= r.u0 || u0 >= r.u1 || v1 <= r.v0 || v0 >= r.v1) continue;
            const float unit = static_cast<float>(std::sqrt(scale[part].second > 0 ? scale[part].first / scale[part].second : wide / flat)) * set.pixel;                // a pixel in the world
            const float du = (r.u1 - r.u0) / static_cast<float>(r.nu - 1), dv = (r.v1 - r.v0) / static_cast<float>(r.nv - 1);
            const int kind = r.glass ? 1 : 2;
            std::vector<std::uint16_t>& to = kind == 2 ? shaped : plan.index;
            for (const auto& ear : ears) {
                Poly in = whole, a, b;
                for (int k = 0; k < 3 && !in.empty(); ++k) { const P2 p = r.edge[ear[k]], q = r.edge[ear[(k + 1) % 3]]; const float nu = p.v - q.v, nv = q.u - p.u, l = 1 / std::sqrt(nu * nu + nv * nv); Split(in, nu * l, nv * l, (nu * p.u + nv * p.v) * l, &a, nullptr); in.swap(a); }
                if (in.empty() || std::fabs(Area(in)) < 1e-11f) continue;
                cut = any = true;
                // what is left outside of this ear
                std::vector<Poly> next;
                for (Poly& o : outside) {
                    Poly rest = o;
                    for (int k = 0; k < 3 && !rest.empty(); ++k) { const P2 p = r.edge[ear[k]], q = r.edge[ear[(k + 1) % 3]]; const float nu = p.v - q.v, nv = q.u - p.u, l = 1 / std::sqrt(nu * nu + nv * nv); Split(rest, nu * l, nv * l, (nu * p.u + nv * p.v) * l, &a, &b); if (b.size() >= 3 && std::fabs(Area(b)) > 1e-12f) next.push_back(b); rest.swap(a); }
                }
                outside.swap(next);
                // the net: first strips down, then squares, then each square across, so that the shape bends the same way everywhere
                float x0 = 9, x1 = -9; for (const Point& p : in) { x0 = std::min(x0, p.p.u); x1 = std::max(x1, p.p.u); }
                Poly strip, more = in;
                for (int i = std::max(1, static_cast<int>((x0 - r.u0) / du)); !more.empty(); ++i) {
                    if (i < r.nu - 1 && r.u0 + du * static_cast<float>(i) < x1) { Split(more, -1, 0, -(r.u0 + du * static_cast<float>(i)), &strip, &a); more.swap(a); } else { strip = more; more.clear(); }
                    if (strip.empty()) continue;
                    float y0 = 9, y1 = -9; for (const Point& p : strip) { y0 = std::min(y0, p.p.v); y1 = std::max(y1, p.p.v); }
                    Poly cell, down = strip;
                    for (int j = std::max(1, static_cast<int>((y0 - r.v0) / dv)); !down.empty(); ++j) {
                        if (j < r.nv - 1 && r.v0 + dv * static_cast<float>(j) < y1) { Split(down, 0, -1, -(r.v0 + dv * static_cast<float>(j)), &cell, &b); down.swap(b); } else { cell = down; down.clear(); }
                        if (cell.size() < 3 || std::fabs(Area(cell)) < 1e-12f) continue;
                        std::vector<int> k; for (const Point& p : cell) k.push_back(spot(p, Depth(r, p.p) * unit, kind));
                        fan(k, to);
                        // walls: the sides of this piece that lie on the outline itself (not on a cut between two ears)
                        for (std::size_t s = 0; s < cell.size(); ++s) {
                            const Point &p = cell[s], &q = cell[(s + 1) % cell.size()];
                            for (int e = 0; e < 3; ++e) {
                                const int g = ear[e], h = ear[(e + 1) % 3];
                                if (h != (g + 1) % static_cast<int>(r.edge.size())) continue;
                                const P2 m = r.edge[g], o = r.edge[h]; const float nu = m.v - o.v, nv = o.u - m.u, l = 1 / std::sqrt(nu * nu + nv * nv), d = (nu * m.u + nv * m.v) * l;
                                if (std::fabs((nu * p.p.u + nv * p.p.v) * l - d) > 2e-6f || std::fabs((nu * q.p.u + nv * q.p.v) * l - d) > 2e-6f) continue;
                                const float dp = Depth(r, p.p) * unit, dq = Depth(r, q.p) * unit;
                                if (std::fabs(dp) + std::fabs(dq) < 0.05f * unit) break;
                                fan({spot(q, dq, 3), spot(p, dp, 3), spot(p, 0, 3), spot(q, 0, 3)}, shaped);
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (!cut) { for (const int k : v) plan.index.push_back(static_cast<std::uint16_t>(k)); continue; }
        for (const Poly& o : outside) { std::vector<int> k; for (const Point& p : o) k.push_back(spot(p, 0, 0)); fan(k, plan.index); }
    }
    plan.first = static_cast<int>(plan.index.size());
    plan.index.insert(plan.index.end(), shaped.begin(), shaped.end());
    return any && good && plan.out() <= 65000;
}
// c: the corners of the mesh (plan.corners of them), room for plan.out().
inline void Apply(const Plan& plan, Corner* c) {
    static thread_local std::vector<V3> way;
    way.resize(plan.group.empty() ? 0 : plan.group.size() - 1);
    for (std::size_t g = 0; g < way.size(); ++g) { V3 sum; for (std::uint32_t q = plan.group[g]; q < plan.group[g + 1]; ++q) sum = sum + c[plan.same[q]].n; way[g] = Unit(sum); }
    Corner* o = c + plan.corners;
    for (const Plan::New& w : plan.add) {
        const Corner &a = c[w.a], &b = c[w.b], &d = c[w.c];
        const float wa = 1 - w.wb - w.wc;
        const V3 n = Unit(a.n * wa + b.n * w.wb + d.n * w.wc);
        o->p = a.p * wa + b.p * w.wb + d.p * w.wc - Unit(way[w.ga] * wa + way[w.gb] * w.wb + way[w.gc] * w.wc) * w.in;
        o->n = w.kind >= 2 ? V3{} : n;
        o->u = a.u * wa + b.u * w.wb + d.u * w.wc; o->v = a.v * wa + b.v * w.wb + d.v * w.wc;
        ++o;
    }
    for (std::size_t i = static_cast<std::size_t>(plan.first); i + 2 < plan.index.size(); i += 3) {
        Corner &a = c[plan.index[i]], &b = c[plan.index[i + 1]], &d = c[plan.index[i + 2]];
        const V3 n = Cross(b.p - a.p, d.p - a.p);
        a.n = a.n + n; b.n = b.n + n; d.n = d.n + n;
    }
    for (std::size_t i = 0; i < plan.add.size(); ++i) if (plan.add[i].kind >= 2) {        // which way round the game's triangles go does not matter: the normal of the surface decides
        const Plan::New& w = plan.add[i];
        Corner& q = c[static_cast<std::size_t>(plan.corners) + i];
        q.n = Unit(q.n);
        if (w.kind == 2 && Dot(q.n, c[w.a].n + c[w.b].n + c[w.c].n) < 0) q.n = q.n * -1.0f;
    }
}
}  // namespace armbat::rio_parts
