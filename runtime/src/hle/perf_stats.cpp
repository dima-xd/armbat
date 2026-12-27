#include "armbat/perf_stats.h"

#include <array>
#include <atomic>
#include <mutex>
#include <time.h>

#include "armbat/log.h"

namespace armbat::perf {
namespace {

constexpr int kCapacity = 512;
constexpr int64_t kNanosPerSecond = 1000000000LL;

std::atomic<bool> g_enabled{false};
std::mutex g_mutex;
std::array<int64_t, kCapacity> g_frames{};
int g_head = 0;
int g_count = 0;

}  // namespace

void Configure(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_head = 0;
        g_count = 0;
    }
    g_enabled.store(enabled, std::memory_order_release);
    ARMBAT_LOG_INFO("Armbat", "perf: overlay %s", enabled ? "enabled" : "disabled");
}

void RecordFrame() {
    if (!g_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t ns = static_cast<int64_t>(ts.tv_sec) * kNanosPerSecond + ts.tv_nsec;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_frames[g_head] = ns;
    g_head = (g_head + 1) % kCapacity;
    if (g_count < kCapacity) {
        ++g_count;
    }
}

int Snapshot(int64_t* out, int capacity) {
    if (out == nullptr || capacity <= 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    const int count = g_count < capacity ? g_count : capacity;
    // Keep the newest timestamps in chronological order.
    const int start = (g_head - g_count + kCapacity) % kCapacity;
    const int offset = g_count - count;
    for (int i = 0; i < count; ++i) {
        out[i] = g_frames[(start + offset + i) % kCapacity];
    }
    return count;
}

}  // namespace armbat::perf
