#pragma once
// Windows of cars flickered (30 Dec, his "crazy car flicker", caught at 90 pictures a second: the rear window dark, clear, dark). The game draws what is see-through from far to near, sorted by the distance of
// each part's origin. The parts of one car hang on the same origin, so those distances differ by the last digits only, and those change from picture to picture: now one window came first, now the other.
// Distances that are as good as the same are therefore made the same, and those parts always come in the same order. files/rio_order: 0 = as before, 2 = also counts in the log what changed places.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>
namespace rio_order {
struct Entry { std::uint32_t node, part, material; std::int32_t priority; float distance; };
static_assert(sizeof(Entry) == 20);
constexpr float kNear = 6000.0f * 6000.0f;           // 60 m, squared, in cm
constexpr float kSame = 1.0004f;                     // squared: 0.2 parts in a thousand, 2 mm at 10 m
struct Order {
    struct Item { Entry* at; float d; };
    std::vector<Item> near;
    void Steady(Entry* list, std::uint32_t count) {
        near.clear();
        for (std::uint32_t i = 0; i < count; ++i) if (list[i].distance > 0 && list[i].distance < kNear) near.push_back({&list[i], list[i].distance});
        if (near.size() < 2) return;
        std::sort(near.begin(), near.end(), [](const Item& a, const Item& b) { return a.at->priority != b.at->priority ? a.at->priority < b.at->priority : a.d < b.d; });
        for (std::size_t from = 0; from < near.size();) {
            std::size_t to = from + 1;
            while (to < near.size() && near[to].at->priority == near[from].at->priority && near[to].d <= near[from].d * kSame) ++to;       // measured from the first, so a long row of parts does not become one
            if (to - from > 1) {
                std::sort(near.begin() + static_cast<std::ptrdiff_t>(from), near.begin() + static_cast<std::ptrdiff_t>(to), [](const Item& a, const Item& b) { return a.at->node != b.at->node ? a.at->node < b.at->node : a.at->part < b.at->part; });
                float low = near[from].d;
                for (std::size_t i = from; i < to; ++i) low = std::min(low, near[i].d);
                for (std::size_t i = from; i < to; ++i) near[i].at->distance = low * (1.0f + 5e-7f * static_cast<float>(i - from));
            }
            from = to;
        }
    }
    // For the log: neighbours that stood the other way round one picture before, and how far apart they are (parts in a million).
    std::unordered_map<std::uint64_t, float> before, now;
    int pictures = 0, flips = 0, close = 0;
    float widest = 0;
    static std::uint64_t Key(const Entry& e) { return static_cast<std::uint64_t>(e.node) << 32 | e.part; }
    void Count(const Entry* list, std::uint32_t count) {
        std::vector<const Entry*> v;
        for (std::uint32_t i = 0; i < count; ++i) if (list[i].distance > 0 && list[i].distance < kNear) v.push_back(&list[i]);
        std::sort(v.begin(), v.end(), [](const Entry* a, const Entry* b) { return a->distance < b->distance; });
        for (std::size_t i = 0; i < v.size(); ++i) {
            now[Key(*v[i])] = v[i]->distance;
            if (i == 0) continue;
            const float gap = v[i]->distance / v[i - 1]->distance - 1;
            if (gap > 0.003f) continue;
            ++close;
            const auto a = before.find(Key(*v[i - 1])), b = before.find(Key(*v[i]));
            if (a != before.end() && b != before.end() && a->second > b->second) { ++flips; widest = std::max(widest, gap); }
        }
    }
    void Picture() { before.swap(now); now.clear(); ++pictures; }
};
}  // namespace rio_order
