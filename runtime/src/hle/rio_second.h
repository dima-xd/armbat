// A second core for the city's corners (30 Dec). Every piece of the city that is drawn is looked at whole first (rio_static.h); that was a tenth of the time of a picture on Max, all of it on the one thread that
// runs the game. The same pieces are drawn in nearly every picture, so a helper looks at last picture's pieces as soon as the game has finished moving things and begins to choose what is seen. When their draws
// come, a piece the helper found unchanged needs no second look; what it has not reached yet, or found changed, is looked at on the spot as before. Nobody ever waits for the helper's answers.
// Measured on the tablet 30 Dec (Max, second core off/on): junction 85/82 fps, high street 81/78, beach 87/88, heavy place 84/87: the answers were right, but nothing is won, so it is off.
// files/rio_second: 0 = off (default), 1 = on, 2 = on trial: everything is looked at on the spot as well and the log counts how often the helper's answer would have been wrong.
// The helper copies through the kernel (process_vm_readv): memory the game has just given back is then an error code, not a crash.
#pragma once
#include <sys/uio.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
namespace rio_static {
inline std::uint64_t Word(const std::byte* p) { std::uint64_t v; std::memcpy(&v, p, 8); return v; }
inline std::uint64_t Whole(const std::byte* p, std::size_t size) {                     // four rows side by side: 32 bytes in the time of one step
    std::uint64_t h[4] = {0x9e3779b97f4a7c15ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull, 0x27d4eb2f165667c5ull}; std::size_t i = 0;
    const auto step = [&h](int k, std::uint64_t v) { h[k] = (h[k] ^ v) * 0xff51afd7ed558ccdull; h[k] ^= h[k] >> 32; };
    for (; i + 32 <= size; i += 32) { step(0, Word(p + i)); step(1, Word(p + i + 8)); step(2, Word(p + i + 16)); step(3, Word(p + i + 24)); }
    for (; i + 8 <= size; i += 8) step(0, Word(p + i));
    for (; i < size; ++i) step(1, static_cast<unsigned char>(p[i]));
    for (int k = 1; k < 4; ++k) step(0, h[k] + static_cast<std::uint64_t>(k));
    return h[0];
}

class Helper {
public:
    static constexpr std::uint32_t kMost = 32768, kNone = 0xffffffff;
    ~Helper() { if (thread_.joinable()) { { const std::lock_guard l(mutex_); end_ = true; } wake_.notify_one(); thread_.join(); } }
    int mode = 0;
    std::uint64_t saved = 0, looked = 0, wrong = 0;            // pieces that needed no look, looked at on the spot, wrong answers (on trial)

    /** The game's thread, once a picture, when nothing in the city moves any more: last picture's list goes to the helper. */
    void Begin(std::uint32_t picture) {
        if (picture == picture_) return;
        picture_ = picture;
        stop_.store(true, std::memory_order_relaxed);
        while (busy_.load(std::memory_order_acquire)) std::this_thread::yield();                // at most the handful it is reading
        stop_.store(false, std::memory_order_relaxed);
        if (broken_.load(std::memory_order_relaxed)) mode = 0;
        built_ ^= 1; jobs_[built_].clear();
        if (mode == 0 || jobs_[built_ ^ 1].empty()) return;
        if (ok_ == nullptr) { ok_.reset(new std::atomic<std::uint32_t>[kMost]); for (std::uint32_t i = 0; i < kMost; ++i) ok_[i].store(0, std::memory_order_relaxed); }
        if (!thread_.joinable()) thread_ = std::thread([this] { Run(); });
        busy_.store(true, std::memory_order_release);
        { const std::lock_guard l(mutex_); ++work_; }
        wake_.notify_one();
    }
    /** The helper has seen this piece in this picture and it was as noted. `made` = the picture its job was written down in. */
    bool Same(std::uint32_t job, std::uint32_t made, std::uint32_t picture) const {
        return job < kMost && made + 1 == picture && picture == picture_ && ok_ != nullptr && ok_[job].load(std::memory_order_acquire) == picture;
    }
    std::uint32_t Note(const std::byte* from, std::size_t size, std::uint64_t whole) {
        std::vector<Job>& to = jobs_[built_];
        if (mode == 0 || to.size() >= kMost) return kNone;
        to.push_back({from, whole, static_cast<std::uint32_t>(size)});
        return static_cast<std::uint32_t>(to.size() - 1);
    }

private:
    struct Job { const std::byte* from; std::uint64_t whole; std::uint32_t size; };
    void Run() {
        std::uint64_t done = 0;
        std::vector<std::byte> room(std::size_t{64} << 10);
        for (;;) {
            { std::unique_lock l(mutex_); wake_.wait(l, [&] { return end_ || work_ != done; }); if (end_) return; done = work_; }
            const std::vector<Job>& jobs = jobs_[built_ ^ 1]; const std::uint32_t picture = picture_;
            for (std::size_t i = 0; i < jobs.size() && !stop_.load(std::memory_order_relaxed);) {
                iovec from[64]; int parts = 0; std::size_t bytes = 0, end = i;
                for (; end < jobs.size() && bytes + jobs[end].size <= room.size(); ++end) {
                    const Job& j = jobs[end];
                    if (parts > 0 && static_cast<std::byte*>(from[parts - 1].iov_base) + from[parts - 1].iov_len == j.from) from[parts - 1].iov_len += j.size;
                    else if (parts == 64) break;
                    else from[parts++] = {const_cast<std::byte*>(j.from), j.size};
                    bytes += j.size;
                }
                iovec to{room.data(), bytes};
                const ssize_t got = ::process_vm_readv(::getpid(), &to, 1, from, static_cast<unsigned long>(parts), 0);
                if (got < 0 && errno != EFAULT) { broken_.store(true, std::memory_order_relaxed); break; }        // not allowed here: everything as before
                std::size_t at = 0;
                for (std::size_t k = i; k < end && got > 0; at += jobs[k].size, ++k) {
                    if (at + jobs[k].size > static_cast<std::size_t>(got)) break;
                    if (Whole(room.data() + at, jobs[k].size) == jobs[k].whole) ok_[k].store(picture, std::memory_order_release);
                }
                i = end;
            }
            busy_.store(false, std::memory_order_release);
        }
    }
    std::vector<Job> jobs_[2];
    std::unique_ptr<std::atomic<std::uint32_t>[]> ok_;
    int built_ = 0;
    std::uint32_t picture_ = kNone;
    std::atomic<bool> busy_{false}, stop_{false}, broken_{false};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::uint64_t work_ = 0;
    bool end_ = false;
    std::thread thread_;
};
}  // namespace rio_static
