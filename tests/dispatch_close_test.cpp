// Closing an HLE registry waits for a running handler and refuses new calls;
// this exercises the atomic gate against a concurrent close.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/hle.h"

namespace {

constexpr std::uint32_t kReturnTrap = 0x00001000;
constexpr std::uint32_t kStack = 0x00100000;
constexpr std::uint32_t kStackSize = 0x00010000;
constexpr std::uint32_t kStubBase = 0x00e00000;

int failures = 0;

void Check(bool condition, const char* what) {
    std::printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

bool RunIteration() {
    armbat::GuestArena arena;
    if (!arena.Ok() || !arena.Map(kReturnTrap, 0x1000) || !arena.Map(kStack, kStackSize)) {
        return false;
    }
    const std::uint32_t halt = 0xEF000000u;  // svc #0
    std::memcpy(arena.Ptr(kReturnTrap), &halt, sizeof(halt));
    armbat::A32Machine machine(arena);
    machine.SetReturnTrap(kReturnTrap);
    machine.SetSp(kStack + kStackSize - 64);

    std::mutex lock;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    std::atomic<int> handler_calls{0};
    armbat::HleRegistry hle(machine, arena, kStubBase);
    hle.Add("gate_wait", [&](armbat::HleCall& call) {
        handler_calls.fetch_add(1);
        call.Return(7);
        std::unique_lock guard(lock);
        entered = true;
        cv.notify_all();
        cv.wait(guard, [&] { return release; });
    });
    std::string error;
    if (!hle.Prepare(&error)) {
        return false;
    }
    const std::uint32_t stub = hle.Resolve("gate_wait");
    if (stub == 0) {
        return false;
    }

    std::uint32_t result = 0;
    std::thread runner([&] { result = machine.CallFunction(stub, {}); });
    {
        std::unique_lock guard(lock);
        if (!cv.wait_for(guard, std::chrono::seconds(2), [&] { return entered; })) {
            guard.unlock();
            hle.CloseDispatch();
            runner.join();
            return false;
        }
    }
    std::atomic<bool> close_started{false};
    std::atomic<bool> close_done{false};
    std::thread closer([&] {
        close_started.store(true, std::memory_order_release);
        hle.CloseDispatch();
        close_done.store(true, std::memory_order_release);
    });
    while (!close_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Check(!close_done.load(std::memory_order_acquire),
          "close waits while a handler is active");
    {
        std::lock_guard guard(lock);
        release = true;
        cv.notify_all();
    }
    closer.join();
    runner.join();
    Check(close_done.load(std::memory_order_acquire),
          "close returns after the handler finishes");
    Check(result == 7, "the active handler ran to completion");
    const int before = handler_calls.load();
    machine.CallFunction(stub, {});
    Check(handler_calls.load() == before, "a closed registry refuses new calls");
    hle.CloseDispatch();
    Check(true, "a second close returns");
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (int i = 0; i < 4; ++i) {
        if (!RunIteration()) {
            std::printf("dispatch close iteration %d failed to set up\n", i);
            return 2;
        }
    }
    std::printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
