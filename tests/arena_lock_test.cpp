// Recursive read leases must not deadlock while a writer waits on the same arena.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#include "armbat/guest_arena.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    std::printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

bool RunIteration() {
    armbat::GuestArena arena;
    constexpr std::uint32_t kBase = 0x00100000;
    constexpr std::uint32_t kBaseSize = 0x00002000;
    constexpr std::uint32_t kOther = 0x00200000;
    if (!arena.Ok() || !arena.Map(kBase, kBaseSize)) {
        return false;
    }
    std::mutex lock;
    std::condition_variable cv;
    bool reader_locked = false;
    bool writer_started = false;
    bool reader_done = false;
    bool writer_ok = false;
    std::uint64_t end = 0;
    bool any = false;
    std::thread reader([&] {
        const auto lease = arena.LockForRead();
        {
            std::unique_lock guard(lock);
            reader_locked = true;
            cv.notify_all();
            cv.wait(guard, [&] { return writer_started; });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        end = arena.MappedEnd(kBase);
        any = arena.AnyMapped(kBase, 1);
        {
            std::lock_guard guard(lock);
            reader_done = true;
            cv.notify_all();
        }
        (void)lease;
    });
    std::thread writer([&] {
        {
            std::unique_lock guard(lock);
            cv.wait(guard, [&] { return reader_locked; });
            writer_started = true;
            cv.notify_all();
        }
        const bool ok = arena.Map(kOther, 0x1000);
        {
            std::lock_guard guard(lock);
            writer_ok = ok;
            cv.notify_all();
        }
    });
    {
        std::unique_lock guard(lock);
        if (!cv.wait_for(guard, std::chrono::seconds(2), [&] { return reader_done; })) {
            std::printf("  FAIL recursive lease deadlocked\n");
            std::fflush(stdout);
            std::quick_exit(1);
        }
    }
    reader.join();
    writer.join();
    Check(end == kBase + kBaseSize, "MappedEnd works under a waiting writer");
    Check(any, "AnyMapped works under a waiting writer");
    Check(writer_ok, "writer completes after the recursive reader releases");
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 0; i < 4; ++i) {
        if (!RunIteration()) {
            std::printf("arena lock iteration %d failed to set up\n", i);
            return 2;
        }
    }
    std::printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
