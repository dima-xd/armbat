#pragma once
// Revival: city pieces that stand behind big walls are not listed for drawing. files/rio_walls.bin (tools/walls in the game's repository) holds the big solid triangles of the city, by cells.
// For every new camera the ones within 300 m go into a small picture of distances, 120 x 76 (240 x 152 left out 1 % more for three times the work); a piece is hidden when its whole box lies behind everything in the part of the picture that
// it covers. All of it leans to one side: walls count from their front only, the picture shrinks by a spot at every edge, and what is unclear counts as seen. files/rio_hidden = 0: off.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#if defined(__ARM_NEON) && defined(__aarch64__)
#include <arm_neon.h>
#endif
namespace armbat::rio_walls {
struct Walls {
    static constexpr int kW = 120, kH = 76, kCell = 6400, kSide = 32;       // the city reaches from -76 000 to 83 000
    static_assert(kW % 4 == 0 && kH % 4 == 0);
    static constexpr float kNear = 20, kLow = -102400;
    float reach = 30000;                                                     // walls up to here hide what is behind them; 15000 up to 30 Dec, files/rio_hidden = metres
    struct Tri { float p[9]; };                                              // not rounded: seen along its edge a wall 2 cm off counted as seen from the front
    std::vector<Tri> tri;
    std::vector<float> way[8];                                               // of every wall, worked out once: its direction (length 1), how far out it lies, its first corner, the length its direction had
    std::vector<unsigned char> keep;
    std::uint32_t start[kSide * kSide + 1] = {};
    float small = 3e-4f;                                                     // a wall smaller than this in the picture (two spots) is passed over: with walls from 4 m2 on there are 128,000
    float seen_from[35] = {};                                                // place, view and lens that the picture belongs to
    float m[16] = {};
    float raw[kH][kW], wide[kH][kW], near[kH][kW], block[kH / 4][kW / 4];            // 1 / distance: raw, shrunk by one, smallest of 4 x 4
    float tiny = 0;                                                          // a piece whose box is smaller than this both ways (dots of a picture 3000 wide) is left out too: files/rio_tiny
    bool good = false, lens_ok = false;
    int drawn = 0, asked = 0, left_out = 0, too_small = 0, looks = 0;
    double spent = 0;
    int now_asked = 0; bool few = false;                                     // few pieces, as on the preset Low: the check would cost more than it spares (measured 29 Dec: 50 -> 58 ms, slowed)
    void Next() { few = now_asked < (few ? 800 : 600); now_asked = 0; }        // once a picture; half of the pieces ask in each, and since the trees are in one piece there are fewer (3000 and 2400 before)

    bool Read(const char* path) {                                            // "RIOW", n, 1025 starts, n triangles
        std::FILE* const f = std::fopen(path, "rb");
        if (f == nullptr) return false;
        char head[4]; std::uint32_t n = 0;
        bool ok = std::fread(head, 1, 4, f) == 4 && std::memcmp(head, "RIOW", 4) == 0 && std::fread(&n, 4, 1, f) == 1 && n < 400000 && std::fread(start, 4, kSide * kSide + 1, f) == kSide * kSide + 1;
        if (ok) { tri.resize(n); ok = std::fread(tri.data(), sizeof(Tri), n, f) == n && start[kSide * kSide] == n; }
        for (int i = 0; ok && i < kSide * kSide; ++i) ok = start[i] <= start[i + 1];
        std::fclose(f);
        if (!ok) tri.clear();
        for (auto& w : way) w.resize(tri.size());
        for (std::size_t i = 0; i < tri.size(); ++i) {
            const float* const p = tri[i].p;
            const float ax = p[3] - p[0], ay = p[4] - p[1], az = p[5] - p[2], bx = p[6] - p[0], by = p[7] - p[1], bz = p[8] - p[2];
            const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx, size = std::sqrt(nx * nx + ny * ny + nz * nz), k = size > 0 ? 1 / size : 0;
            const float w[8] = {nx * k, ny * k, nz * k, 0, p[0], p[1], p[2], size};
            for (int c = 0; c < 8; ++c) way[c][i] = w[c];
        }
        return ok;
    }
    struct P { float x, y, w; };
    void Fill(const P& a, const P& b, const P& c) {                          // x, y in spots, w = 1 / distance: goes straight over the picture
        const float x0 = std::min({a.x, b.x, c.x}), x1 = std::max({a.x, b.x, c.x}), y0 = std::min({a.y, b.y, c.y}), y1 = std::max({a.y, b.y, c.y});
        if (!(x1 > 0 && x0 < kW && y1 > 0 && y0 < kH)) return;
        const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
        if (!(std::fabs(area) > 1e-4f)) return;
        const float k = 1 / area;
        const int l = static_cast<int>(std::max(x0, 0.0f)), r = static_cast<int>(std::min(x1, kW - 1.0f)), t = static_cast<int>(std::max(y0, 0.0f)), e = static_cast<int>(std::min(y1, kH - 1.0f));
        const float ux = (c.y - a.y) * k, uy = -(c.x - a.x) * k, vx = -(b.y - a.y) * k, vy = (b.x - a.x) * k, wx = ux * (b.w - a.w) + vx * (c.w - a.w);
        for (int y = t; y <= e; ++y) {
            const float dy = y + 0.5f - a.y, dx = l + 0.5f - a.x;
            const float u0 = ux * dx + uy * dy, v0 = vx * dx + vy * dy, w0 = a.w + u0 * (b.w - a.w) + v0 * (c.w - a.w);
            float* const line = raw[y] + l;
            for (int x = 0; x <= r - l; ++x) {                               // no jumps in it: four spots at a time
                const float f = static_cast<float>(x), u = u0 + ux * f, v = v0 + vx * f, w = w0 + wx * f, old = line[x];
                line[x] = ((u >= 0) & (v >= 0) & (u + v <= 1) & (w > old)) ? w : old;
            }
        }
    }
    static bool One(float v) { return std::fabs(std::fabs(v) - 1) < 1e-4f; }
    void Look(const float* place, const float* view, const float* lens) {    // both 4 x 4
        std::memcpy(seen_from, place, 12); std::memcpy(seen_from + 3, view, 64); std::memcpy(seen_from + 19, lens, 64);
        std::memset(raw, 0, sizeof raw);
        drawn = 0; good = lens_ok = false; ++looks;
        const bool rows = One(lens[11]) && lens[15] == 0, columns = !rows && One(lens[14]) && lens[15] == 0;       // the lens tells which way round the numbers are kept
        if (!rows && !columns) return;                                       // not a picture with depth: nothing is hidden
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { float s = 0; for (int k = 0; k < 4; ++k) s += rows ? view[i * 4 + k] * lens[k * 4 + j] : view[k * 4 + i] * lens[j * 4 + k]; m[i * 4 + j] = s; }
        for (int i = 0; i < 16; ++i) if (!std::isfinite(m[i])) return;
        lens_ok = true;
        const auto cell = [](float v) { return std::clamp(static_cast<int>(std::floor((v - kLow) / kCell)), 0, kSide - 1); };
        const int x0 = cell(place[0] - reach), x1 = cell(place[0] + reach), y0 = cell(place[1] - reach), y1 = cell(place[1] + reach);
        for (int cy = y0; cy <= y1; ++cy) for (int cx = x0; cx <= x1; ++cx) {
          const std::uint32_t from = start[cy * kSide + cx], many = start[cy * kSide + cx + 1] - from;
          if (many == 0) continue;
          if (keep.size() < many) keep.resize(many);
          {   // most walls show their back or are too small: plain rows of numbers, four at a time
              const float *const nx = &way[0][from], *const ny = &way[1][from], *const nz = &way[2][from], *const px = &way[4][from], *const py = &way[5][from], *const pz = &way[6][from], *const size = &way[7][from];
              unsigned char* const k = keep.data(); const float a = place[0], b = place[1], c = place[2], least = small;
              for (std::uint32_t i = 0; i < many; ++i) {
                  const float dx = a - px[i], dy = b - py[i], dz = c - pz[i], off = dx * nx[i] + dy * ny[i] + dz * nz[i], far2 = dx * dx + dy * dy + dz * dz, seen = off * size[i];
                  // off > 3: from behind it is not drawn, nearer than 3 cm to its plane it covers nothing; the other: it covers less than a few spots
                  k[i] = static_cast<unsigned char>((off > 3.0f) & (seen * seen >= least * least * far2 * far2 * far2));
              }
          }
          for (std::uint32_t n_ = 0; n_ < many; ++n_) {
            if (!keep[n_]) continue;
            const std::uint32_t i = from + n_;
            float p[3][3], q[3][3];
            for (int c = 0; c < 3; ++c) { p[c][0] = tri[i].p[c * 3]; p[c][1] = tri[i].p[c * 3 + 1]; p[c][2] = tri[i].p[c * 3 + 2]; }
            int out[4] = {0, 0, 0, 0};
            for (int c = 0; c < 3; ++c) {
                for (int j = 0, a = 0; j < 4; ++j) if (j != 2) q[c][a++] = p[c][0] * m[j] + p[c][1] * m[4 + j] + p[c][2] * m[8 + j] + m[12 + j];       // x, y, distance
                out[0] += q[c][0] > q[c][2]; out[1] += q[c][0] < -q[c][2]; out[2] += q[c][1] > q[c][2]; out[3] += q[c][1] < -q[c][2];
            }
            if (out[0] == 3 || out[1] == 3 || out[2] == 3 || out[3] == 3) continue;
            P s[4]; int n = 0;
            for (int c = 0; c < 3; ++c) {
                const float* const a = q[c]; const float* const b = q[(c + 1) % 3];
                const auto put = [&](float x, float y, float w) { s[n++] = {(x / w + 1) * (kW / 2), (1 - y / w) * (kH / 2), 1 / w}; };
                if (a[2] >= kNear) put(a[0], a[1], a[2]);
                if ((a[2] >= kNear) != (b[2] >= kNear)) { const float t = (kNear - a[2]) / (b[2] - a[2]); put(a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, kNear); }
            }
            if (n < 3) continue;
            ++drawn;
            Fill(s[0], s[1], s[2]);
            if (n == 4) Fill(s[0], s[2], s[3]);
          }
        }
        // smallest of 3 x 3, then of 4 x 4, one way after the other: plain rows of numbers, which the compiler does four at a time (written spot by spot it was most of the 0.8 ms)
        const auto less = [](float a, float b) { return a < b ? a : b; };
        for (int y = 0; y < kH; ++y) {
            const float* const r = raw[y]; float* const o = wide[y];
            for (int x = 1; x < kW - 1; ++x) o[x] = less(less(r[x - 1], r[x]), r[x + 1]);
            o[0] = less(r[0], r[1]); o[kW - 1] = less(r[kW - 2], r[kW - 1]);
        }
        for (int y = 0; y < kH; ++y) {
            const float* const u = wide[y > 0 ? y - 1 : 0]; const float* const c = wide[y]; const float* const d = wide[y < kH - 1 ? y + 1 : y]; float* const o = near[y];
            for (int x = 0; x < kW; ++x) o[x] = less(less(u[x], c[x]), d[x]);
        }
        for (int y = 0; y < kH; y += 4) {
            float row[kW];
            for (int x = 0; x < kW; ++x) row[x] = less(less(near[y][x], near[y + 1][x]), less(near[y + 2][x], near[y + 3][x]));
            for (int x = 0; x < kW / 4; ++x) block[y / 4][x] = less(less(row[x * 4], row[x * 4 + 1]), less(row[x * 4 + 2], row[x * 4 + 3]));
        }
        good = drawn > 0;
    }
    // place, then world 132, view 200 and lens 268 bytes in (seen on the tablet 29 Dec): glitch's SViewFrustum
    bool Hidden(const unsigned char* frustum, const float* box) {
        ++now_asked;
        if (few) return false;
        // 12,000 questions a picture: place, two rows of the view with its shift and the lens's first numbers tell two cameras apart as well as all 35 do
        const auto same = [frustum, this](std::size_t from, const float* to) { std::uint64_t a, b; std::memcpy(&a, frustum + from, 8); std::memcpy(&b, to, 8); return a == b; };
        if (!(same(0, seen_from) && same(4, seen_from + 1) && same(200, seen_from + 3) && same(232, seen_from + 11) && same(248, seen_from + 15) && same(256, seen_from + 17) && same(268, seen_from + 19) && same(288, seen_from + 24))) {
            float now[35]; std::memcpy(now, frustum, 12); std::memcpy(now + 3, frustum + 200, 64); std::memcpy(now + 19, frustum + 268, 64);
            const auto t = std::chrono::steady_clock::now(); Look(now, now + 3, now + 19); spent += std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count(); }
        ++asked;
        if (!good && !(lens_ok && tiny > 0)) return false;
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f, w0 = 1e9f;
        const float dx = box[3] - box[0], dy = box[4] - box[1], dz = box[5] - box[2];
        const float px = box[0] * m[0] + box[1] * m[4] + box[2] * m[8] + m[12], py = box[0] * m[1] + box[1] * m[5] + box[2] * m[9] + m[13], pw = box[0] * m[3] + box[1] * m[7] + box[2] * m[11] + m[15];
#if defined(__ARM_NEON) && defined(__aarch64__)
        // the eight corners, four at a time (29 Dec: this was 4 % of a picture in the high street)
        static const float kI[4] = {0, 1, 0, 1}, kJ[4] = {0, 0, 1, 1};
        const float32x4_t i = vmulq_n_f32(vld1q_f32(kI), dx), j = vmulq_n_f32(vld1q_f32(kJ), dy);
        const auto base = [&](float p, float a, float b) { return vmlaq_n_f32(vmlaq_n_f32(vdupq_n_f32(p), i, a), j, b); };
        const float32x4_t wa = base(pw, m[3], m[7]), wb = vaddq_f32(wa, vdupq_n_f32(dz * m[11])), w = vminq_f32(wa, wb);
        w0 = vminvq_f32(w);
        if (!(w0 > 100)) return false;
        const float32x4_t one = vdupq_n_f32(1), ka = vdivq_f32(one, wa), kb = vdivq_f32(one, wb), ax = base(px, m[0], m[4]), ay = base(py, m[1], m[5]);
        const float32x4_t xa = vmulq_f32(ax, ka), xb = vmulq_f32(vaddq_f32(ax, vdupq_n_f32(dz * m[8])), kb), ya = vmulq_f32(ay, ka), yb = vmulq_f32(vaddq_f32(ay, vdupq_n_f32(dz * m[9])), kb);
        x0 = vminvq_f32(vminq_f32(xa, xb)); x1 = vmaxvq_f32(vmaxq_f32(xa, xb)); y0 = vminvq_f32(vminq_f32(ya, yb)); y1 = vmaxvq_f32(vmaxq_f32(ya, yb));
#else
        for (int c = 0; c < 8; ++c) {
            const float i = c & 1 ? dx : 0, j = c & 2 ? dy : 0, l = c & 4 ? dz : 0, w = pw + i * m[3] + j * m[7] + l * m[11];
            if (!(w > 100)) return false;
            const float k = 1 / w, a = (px + i * m[0] + j * m[4] + l * m[8]) * k, b = (py + i * m[1] + j * m[5] + l * m[9]) * k;
            x0 = std::min(x0, a); x1 = std::max(x1, a); y0 = std::min(y0, b); y1 = std::max(y1, b); w0 = std::min(w0, w);
        }
#endif
        if (!(x1 > -1 && x0 < 1 && y1 > -1 && y0 < 1)) return false;        // at the very edge: that is for the game to say
        if ((x1 - x0) * 1500 < tiny && (y1 - y0) * 960 < tiny) { ++too_small; return true; }
        if (!good) return false;
        const float nearest = 1 / (w0 - 40);
        const int l = std::clamp(static_cast<int>((x0 + 1) * (kW / 2)), 0, kW - 1), r = std::clamp(static_cast<int>((x1 + 1) * (kW / 2)), 0, kW - 1);
        const int t = std::clamp(static_cast<int>((1 - y1) * (kH / 2)), 0, kH - 1), e = std::clamp(static_cast<int>((1 - y0) * (kH / 2)), 0, kH - 1);
        if (r - l > 9 && e - t > 9) {
            for (int y = t / 4; y <= e / 4; ++y) for (int x = l / 4; x <= r / 4; ++x) if (block[y][x] <= nearest) return false;
        } else {
            for (int y = t; y <= e; ++y) for (int x = l; x <= r; ++x) if (near[y][x] <= nearest) return false;
        }
        ++left_out;
        return true;
    }
};
}  // namespace armbat::rio_walls
