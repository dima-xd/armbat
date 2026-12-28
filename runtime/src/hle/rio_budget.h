#pragma once
// Revival, P2 step 4: how many people and cars the streets may hold, from what a frame costs.
// Fewer at once when frames come late, slowly more when there is room to spare. Only the limits
// change: nobody disappears in sight, the street just fills less (tools/spawn reads them live).
#include <algorithm>
#include <cmath>
namespace armbat {
struct RioBudget {
    struct Limits { int total, people, parked, driving; };
    static constexpr int kMostDriving = 24;   // tools/pools.py makes the wheel and light pools for 32
    static constexpr float kCrowd = 1.5f;     // above 1 = more than full: only while the processor has a fifth of the frame to spare, or asked for in the menu
    float level = 0.5f;                       // 0 = weak phone, 0.5 = middle, 1 = full streets
    // One frame: time since the last one, processor time of the frame thread, time a frame should take (ms).
    // True once a second when a window ended.
    bool Frame(float dt, float cpu, float target) {
        rest_ = std::max(rest_ - dt, 0.0f);
        if (!(dt > 0) || dt > 250.0f) { Clear(); rest_ = 2000.0f; good_ = bad_ = 0; return false; }   // loading, or the app was away
        if (rest_ > 0) return false;
        now_ += dt; sum_ += dt; cpu_ += cpu; ++frames_;
        late_ += dt > 1.15f * target;
        if (sum_ < 1000.0f) return false;
        const float avg = sum_ / frames_, work = cpu_ / frames_, late = float(late_) / frames_;
        Clear();
        last_avg = avg; last_work = work;
        if (now_ > barred_until_) ceiling_ = kCrowd;
        if (avg > 1.06f * target && late > 0.08f) {
            good_ = 0;
            // Still 57 a second or more: the middle is as low as it goes. Emptier streets are for real trouble.
            // Between 40 and 57 a little less, below that half of the middle: an empty city is worse than a few pictures less (the user, 22 Dec, on the highway).
            const float floor = target < 16.0f ? (avg < 17.5f ? 0.5f : avg < 25.0f ? 0.4f : 0.25f) : 0.1f;
            if (++bad_ >= 2 && level > floor) {
                bad_ = 0;
                level = std::max(level - (avg > 1.4f * target ? 0.2f : 0.1f), floor);
                ceiling_ = level + 0.05f; barred_until_ = now_ + 30000.0f;       // what was too much is not tried again at once
            }
        } else {
            bad_ = 0;
            if (avg < 1.04f * target && work < (level >= 1.0f ? 0.78f : 0.86f) * target) ++good_;
            else if (level > 1.0f && work > 0.88f * target) { good_ = 0; level = std::max(1.0f, level - 0.05f); } else good_ = 0;
            if (level < 0.5f && avg < std::max(1.06f * target, 14.5f)) { good_ = std::max(good_, 0) + 1; if (good_ >= 2) { good_ = 0; level = std::min(level + 0.1f, 0.5f); } }   // back to the middle soon
            else if (good_ >= 3) { good_ = 0; level = std::max(level, std::min({level + 0.05f, ceiling_, kCrowd})); }
        }
        return true;
    }
    static Limits For(float level, bool driving = false) {
        level = std::clamp(level, 0.0f, kCrowd);
        const auto mix = [&](int low, int middle, int high) {
            const float v = level < 0.5f ? low + (middle - low) * level * 2 : middle + (high - middle) * (level * 2 - 1);
            return static_cast<int>(std::lround(v));
        };
        Limits l{0, mix(10, 20, 30), mix(4, 10, 12), std::min(mix(6, 11, 17), kMostDriving)};
        if (driving) {                             // from behind the wheel the road counts, not the pavement: the same number, more of them cars
            const int more = std::min({kMostDriving - l.driving, l.people / 3, 7});
            l.driving += more; l.people -= more;
        }
        l.total = l.people + l.parked + l.driving + 2;
        return l;
    }
    float last_avg = 0, last_work = 0;
private:
    void Clear() { sum_ = cpu_ = 0; frames_ = late_ = 0; }
    float sum_ = 0, cpu_ = 0, rest_ = 2000.0f, ceiling_ = kCrowd;
    double now_ = 0, barred_until_ = 0;
    int frames_ = 0, late_ = 0, good_ = 0, bad_ = 0;
};
}  // namespace armbat
