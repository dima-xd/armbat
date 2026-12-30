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
constexpr float kKeep = 1.006f;                      // squared: who came first in the last picture stays first until it is 3 in a thousand (3 cm at 10 m) the other way: cars shake on their springs
struct Order {
    struct Item { Entry* at; float d; int rank; };
    std::vector<Item> near;
    std::unordered_map<std::uint64_t, int> ranks, next;
    static std::uint64_t Key(const Entry& e) { return static_cast<std::uint64_t>(e.node) << 32 | e.part; }
    // A list of the picture. NewPicture() between two pictures.
    void Steady(Entry* list, std::uint32_t count) {
        near.clear();
        for (std::uint32_t i = 0; i < count; ++i) if (list[i].distance > 0 && list[i].distance < kNear) near.push_back({&list[i], list[i].distance, -1});
        if (near.empty()) return;
        for (Item& e : near) if (const auto known = ranks.find(Key(*e.at)); known != ranks.end()) e.rank = known->second;
        std::sort(near.begin(), near.end(), [](const Item& a, const Item& b) {
            return a.at->priority != b.at->priority ? a.at->priority < b.at->priority : a.d != b.d ? a.d < b.d : a.at->node != b.at->node ? a.at->node < b.at->node : a.at->part < b.at->part; });
        // neighbours change places back; a part moves at most as far as kKeep lets it, because that is asked against the nearest it passes
        for (std::size_t i = 1; i < near.size(); ++i) {
            const Item e = near[i];
            std::size_t to = i;
            while (to > 0 && near[to - 1].at->priority == e.at->priority) {
                const Item& f = near[to - 1];
                const bool known = e.rank >= 0 && f.rank >= 0;
                if (!(known ? e.rank < f.rank && e.d <= f.d * kKeep : e.d <= f.d * kSame && (e.at->node != f.at->node ? e.at->node < f.at->node : e.at->part < f.at->part))) break;
                near[to] = f; --to;
            }
            near[to] = e;
        }
        float last = 0; std::int32_t of = 0;
        for (std::size_t i = 0; i < near.size(); ++i) {
            Item& e = near[i];
            if (i > 0 && e.at->priority == of) e.d = std::max(e.d, last * (1.0f + 5e-7f));
            last = e.d; of = e.at->priority; e.at->distance = e.d;
            next[Key(*e.at)] = static_cast<int>(next.size());
        }
    }
    void NewPicture() { ranks.swap(next); next.clear(); }
    // For the log: neighbours that stood the other way round one picture before, and how far apart they are (parts in a million).
    std::unordered_map<std::uint64_t, float> before, now;
    int pictures = 0, flips = 0, close = 0, after = 0;
    float widest = 0;
    void Count(const Entry* list, std::uint32_t count) {
        std::vector<const Entry*> v;
        for (std::uint32_t i = 0; i < count; ++i) if (list[i].distance > 0 && list[i].distance < kNear) v.push_back(&list[i]);
        std::sort(v.begin(), v.end(), [](const Entry* a, const Entry* b) { return a->distance < b->distance; });
        for (std::size_t i = 0; i < v.size(); ++i) {
            now[Key(*v[i])] = v[i]->distance;
            if (i == 0) continue;
            const float gap = v[i]->distance / v[i - 1]->distance - 1;
            if (gap <= 0.003f) ++close;
            const auto a = before.find(Key(*v[i - 1])), b = before.find(Key(*v[i]));
            if (a != before.end() && b != before.end() && a->second > b->second) { ++flips; if (gap <= 0.003f) widest = std::max(widest, gap); }
        }
    }
    std::unordered_map<std::uint64_t, float> out_before, out_now;
    struct Change { Entry first, second; float first_before, second_before; };
    std::vector<Change> changed;                                    // some of them, named in the log
    int twice = 0;                                                  // entries with the same node and part as another
    void CountAfter(const Entry* list, std::uint32_t count) {       // the same for the order that the game gets
        std::vector<const Entry*> v;
        for (std::uint32_t i = 0; i < count; ++i) if (list[i].distance > 0 && list[i].distance < kNear) v.push_back(&list[i]);
        std::sort(v.begin(), v.end(), [](const Entry* a, const Entry* b) { return a->distance < b->distance; });
        for (std::size_t i = 0; i < v.size(); ++i) {
            if (!out_now.insert_or_assign(Key(*v[i]), v[i]->distance).second) ++twice;
            if (i == 0) continue;
            const auto a = out_before.find(Key(*v[i - 1])), b = out_before.find(Key(*v[i]));
            if (a != out_before.end() && b != out_before.end() && a->second > b->second) {
                ++after;
                if (changed.size() < 12) changed.push_back({*v[i - 1], *v[i], a->second, b->second});
            }
        }
    }
    int lists = 0, near_things = 0, near_runs = 0, far_things = 0, far_runs = 0;
    void Runs(const Entry* list, std::uint32_t count) {             // how often the thing or its material changes from one to the next: each time is a draw
        std::vector<const Entry*> v;
        for (std::uint32_t i = 0; i < count; ++i) v.push_back(&list[i]);
        std::sort(v.begin(), v.end(), [](const Entry* a, const Entry* b) { return a->priority != b->priority ? a->priority > b->priority : a->distance > b->distance; });
        ++lists;
        for (std::size_t i = 0; i < v.size(); ++i) {
            const bool nearer = v[i]->distance < 1e8f, fresh = i == 0 || v[i]->node != v[i - 1]->node || v[i]->material != v[i - 1]->material;
            ++(nearer ? near_things : far_things); if (fresh) ++(nearer ? near_runs : far_runs);
        }
    }
    void Picture() { before.swap(now); now.clear(); out_before.swap(out_now); out_now.clear(); ++pictures; }
};
}  // namespace rio_order
