#pragma once

#include <cstddef>
#include <deque>

namespace armbat {

// The most recent references a guest deleted inside a native call, oldest
// first, whose release the bridge holds back until the call returns (see
// JniBridge MarkDeleted). Past `limit`, the oldest is released at once.
//
// The list is per thread, as a JNI frame is, so it needs no lock of its own.
template <typename Entry>
class DeferredReleases {
public:
    explicit DeferredReleases(std::size_t limit) : limit_(limit) {}

    // Holds `entry` back. An entry pushed out of the far end is handed to
    // `release`, oldest first, and is never handed out again: once released
    // here, the caller's other bookkeeping must find it already gone.
    template <typename Release>
    void Defer(const Entry& entry, Release&& release) {
        entries_.push_back(entry);
        while (entries_.size() > limit_) {
            const Entry oldest = entries_.front();
            entries_.pop_front();
            release(oldest);
        }
    }

    // Forgets every entry without releasing it, for a caller that has just
    // released them all another way (the frames they were deleted in ended).
    void Clear() { entries_.clear(); }

    std::size_t Size() const { return entries_.size(); }
    std::size_t Limit() const { return limit_; }

private:
    std::size_t limit_;
    std::deque<Entry> entries_;
};

}  // namespace armbat
