#pragma once
// The shadows of the beach umbrellas (his remark of 28 Dec: "the shadows on umbrellas are terrible"). In the light pictures of the beaches one dot is half a metre, so a round thing of
// 3 m became a smudge. The pictures are made without them now (tools/shadows/city.py, umbrella_tris.npy) and the ground works out the six-cornered shape and the pole itself, wherever
// the sun stands. Places: tools/shadows/umbrellas.npy; centre, height of the rim, radius (+0.5 = turned the other way).
#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
namespace armbat::rio_umbrella {
constexpr int kMost = 8;
constexpr float kAll[][4] = {
    {-68870, 1691, 716, 152.0f}, {-66642, 3769, 749, 152.0f}, {-19982, -56588, 292, 152.5f}, {-19637, -55942, 373, 138.5f}, {-19609, -57437, 218, 138.5f},
    {-19093, -56308, 326, 152.5f}, {-18920, -54623, 491, 152.0f}, {-18883, -56808, 281, 152.5f}, {-18600, -54458, 473, 139.0f}, {-17912, -54813, 482, 139.0f},
    {-5951, -58666, 288, 152.5f}, {-5605, -58017, 332, 138.5f}, {-5570, -59511, 270, 138.5f}, {-5062, -58385, 318, 152.5f}, {-4852, -58886, 316, 152.5f},
    {12365, -57748, 604, 152.0f}, {17851, -49514, 368, 139.0f}, {17894, -49158, 373, 152.0f}, {21507, -45971, 524, 139.0f}, {21605, -46696, 418, 152.0f},
    {22163, -45949, 474, 152.0f}, {22403, -47167, 356, 139.0f}, {22626, -46232, 409, 152.0f}, {22991, -45635, 470, 152.0f}, {44518, -28518, 216, 152.0f},
    {44682, -28933, 216, 152.0f}, {44903, -29234, 216, 152.0f}, {44986, -28911, 216, 152.0f}, {45234, -29114, 216, 152.0f}, {52781, -43360, 237, 152.0f},
    {53265, -42981, 239, 152.0f}, {53597, -42791, 238, 152.0f}, {53616, -43125, 224, 152.0f}, {54001, -42683, 230, 152.0f}, {60211, -36080, 267, 152.0f},
    {60488, -36130, 266, 152.0f}, {60679, -35852, 275, 152.0f}, {60956, -35769, 279, 152.0f}};
// out: kMost x (x y z radius) from the camera, nearest first, then the way to the sun for each metre up, how dark, which hour is on. z below -90000 = no more.
inline void Fill(float* out, const float* cam, float hour, float grey, bool on) {
    for (int i = 0; i < kMost; ++i) { out[4 * i] = out[4 * i + 1] = out[4 * i + 3] = 0; out[4 * i + 2] = -99999.0f; }
    float* sun = out + 4 * kMost;
    sun[0] = sun[1] = sun[2] = sun[3] = 0;
    static constexpr float t[11] = {6, 7, 8, 9, 10.5f, 12, 13.5f, 15, 16.5f, 17.5f, 18.5f}, az[11] = {88, 100, 113, 128, 155, 185, 215, 243, 268, 285, 298}, el[11] = {5, 16, 30, 43, 54, 60, 55, 44, 29, 17, 6};
    if (!on || !(hour > t[0]) || !(hour < t[10])) return;
    int k = 0;
    while (k < 9 && hour > t[k + 1]) ++k;
    const float f = (hour - t[k]) / (t[k + 1] - t[k]), a = (az[k] + (az[k + 1] - az[k]) * f) * 0.01745329f, e = el[k] + (el[k + 1] - el[k]) * f, up = std::max(e, 14.0f) * 0.01745329f;
    sun[0] = std::cos(a) / std::tan(up); sun[1] = std::sin(a) / std::tan(up); sun[2] = 0.50f * std::clamp((e - 5.0f) / 12.0f, 0.0f, 1.0f) * (1.0f - 0.65f * grey);
    std::pair<float, int> near[kMost];
    int n = 0;
    for (int i = 0; i < static_cast<int>(std::size(kAll)); ++i) {
        const float x = kAll[i][0] - cam[0], y = kAll[i][1] - cam[1], q = x * x + y * y;
        if (q > 225e6f) continue;                       // 150 m
        int at = n < kMost ? n++ : near[n - 1].first > q ? n - 1 : -1;
        if (at < 0) continue;
        while (at > 0 && near[at - 1].first > q) { near[at] = near[at - 1]; --at; }
        near[at] = {q, i};
    }
    for (int i = 0; i < n; ++i) { const float* u = kAll[near[i].second]; float* o = out + 4 * i; o[0] = u[0] - cam[0]; o[1] = u[1] - cam[1]; o[2] = u[2] - cam[2]; o[3] = u[3]; }
}
}  // namespace armbat::rio_umbrella
