#include "armbat/guest_arena.h"
#include "armbat/a32_machine.h"
#include "armbat/trace.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <thread>

namespace armbat {

void ArenaRwLock::lock() {
    writer_mutex_.lock();
    const std::uint64_t previous = state_.fetch_or(kWriter, std::memory_order_acq_rel);
    if ((previous & ~kWriter) != 0) {
        std::unique_lock lock(wait_mutex_);
        idle_.wait(lock, [this] {
            return (state_.load(std::memory_order_acquire) & ~kWriter) == 0;
        });
    }
}

void ArenaRwLock::unlock() {
    state_.fetch_and(~kWriter, std::memory_order_release);
    writer_mutex_.unlock();
}

void ArenaRwLock::lock_shared() {
    for (;;) {
        std::uint64_t state = state_.load(std::memory_order_relaxed);
        if ((state & kWriter) == 0 &&
            state_.compare_exchange_weak(state, state + 1, std::memory_order_acquire,
                                         std::memory_order_relaxed)) {
            return;
        }
        while ((state_.load(std::memory_order_acquire) & kWriter) != 0) {
            std::this_thread::yield();
        }
    }
}

void ArenaRwLock::unlock_shared() {
    if (state_.fetch_sub(1, std::memory_order_acq_rel) == (kWriter | 1)) {
        const std::lock_guard lock(wait_mutex_);
        idle_.notify_all();
    }
}

namespace {

std::uint64_t PageSize() {
    static const std::uint64_t page_size = static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
    return page_size;
}

std::uint64_t PageShift(std::uint64_t page_size) {
    std::uint64_t shift = 0;
    while ((std::uint64_t{1} << shift) < page_size) {
        ++shift;
    }
    return shift;
}

struct ThreadReadLock {
    const GuestArena* arena = nullptr;
    ArenaRwLock* mutex = nullptr;
    std::shared_lock<ArenaRwLock> lock;
    unsigned depth = 0;
};

// Recursive read leases on one thread share the outermost shared_lock.
thread_local std::vector<ThreadReadLock> g_read_locks;

void AcquireThreadReadLock(const GuestArena* arena, ArenaRwLock* mutex) {
    for (ThreadReadLock& entry : g_read_locks) {
        if (entry.arena == arena) {
            if (entry.depth == 0) {
                entry.lock = std::shared_lock<ArenaRwLock>(*mutex);
            }
            ++entry.depth;
            return;
        }
    }
    g_read_locks.push_back(
        ThreadReadLock{arena, mutex, std::shared_lock<ArenaRwLock>(*mutex), 1});
}

void ReleaseThreadReadLock(const GuestArena* arena) {
    for (ThreadReadLock& entry : g_read_locks) {
        if (entry.arena == arena) {
            if (entry.depth > 0) {
                --entry.depth;
            }
            if (entry.depth == 0) {
                entry.lock.unlock();
            }
            return;
        }
    }
}

void ForgetThreadReadLocks(const GuestArena* arena) {
    std::erase_if(g_read_locks, [&](const ThreadReadLock& entry) {
        return entry.arena == arena;
    });
}

}  // namespace

GuestArena::ReadLease::~ReadLease() { Release(); }

GuestArena::ReadLease::ReadLease(ReadLease&& other) noexcept
    : arena_(other.arena_), data_(other.data_), ok_(other.ok_), active_(other.active_) {
    other.arena_ = nullptr;
    other.data_ = nullptr;
    other.active_ = false;
}

GuestArena::ReadLease& GuestArena::ReadLease::operator=(ReadLease&& other) noexcept {
    if (this != &other) {
        Release();
        arena_ = other.arena_;
        data_ = other.data_;
        ok_ = other.ok_;
        active_ = other.active_;
        other.arena_ = nullptr;
        other.data_ = nullptr;
        other.active_ = false;
    }
    return *this;
}

void GuestArena::ReadLease::Release() {
    if (active_ && arena_ != nullptr) {
        arena_->ReleaseReadLock();
    }
    arena_ = nullptr;
    data_ = nullptr;
    ok_ = false;
    active_ = false;
}

void GuestArena::AcquireReadLock() const {
    AcquireThreadReadLock(this, &ranges_mutex_);
}

void GuestArena::ReleaseReadLock() const { ReleaseThreadReadLock(this); }

GuestArena::GuestArena(std::uint64_t size)
    : size_(size), page_size_(PageSize()), page_shift_(PageShift(page_size_)) {
    void* p = mmap(nullptr, static_cast<std::size_t>(size), PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        error_ = strerror(errno);
        return;
    }
    base_ = static_cast<std::byte*>(p);
    // One byte per guest page, all clear: nothing is committed yet.
    pages_ = std::make_unique<std::atomic<std::uint8_t>[]>(
        static_cast<std::size_t>(size_ / page_size_));
    for (std::size_t i = 0; i < size_ / page_size_; ++i) {
        pages_[i].store(0, std::memory_order_relaxed);
    }
    error_ = nullptr;
}

GuestArena::~GuestArena() {
    ForgetThreadReadLocks(this);
    if (base_ != nullptr) {
        munmap(base_, static_cast<std::size_t>(size_));
    }
}

GuestArena::ReadLease GuestArena::LockForRead() {
    ReadLease lease;
    if (!Ok()) {
        return lease;
    }
    AcquireReadLock();
    lease.arena_ = this;
    lease.active_ = true;
    lease.ok_ = true;
    return lease;
}

GuestArena::ReadLease GuestArena::Lease(std::uint32_t address, std::uint64_t length) {
    ReadLease lease;
    if (address == 0 || length == 0) {
        lease.ok_ = true;
        return lease;
    }
    if (!Ok() || address >= size_ || length > size_ - address) {
        return lease;
    }
    AcquireReadLock();
    lease.arena_ = this;
    lease.active_ = true;
    if (!IsMapped(address, length)) {
        lease.Release();
        return lease;
    }
    lease.data_ = base_ + address;
    lease.ok_ = true;
    return lease;
}

GuestArena::ReadLease GuestArena::LeaseString(std::uint32_t address,
                                              std::uint64_t max_length) {
    ReadLease lease;
    if (address == 0) {
        lease.ok_ = true;
        return lease;
    }
    if (!Ok() || address >= size_ || pages_ == nullptr || max_length == 0) {
        return lease;
    }
    AcquireReadLock();
    lease.arena_ = this;
    lease.active_ = true;
    std::uint64_t cursor = address;
    const std::uint64_t limit =
        std::min<std::uint64_t>(size_, static_cast<std::uint64_t>(address) + max_length);
    while (cursor < limit) {
        const std::uint64_t page = cursor >> page_shift_;
        const std::uint8_t state = pages_[page].load(std::memory_order_acquire);
        if (state != kPageReadWrite && state != kPageReadOnly) {
            lease.Release();
            return lease;
        }
        const std::uint64_t page_end = (page + 1) << page_shift_;
        const std::uint64_t run_end = std::min(limit, std::min<std::uint64_t>(page_end, size_));
        const char* chunk = reinterpret_cast<const char*>(base_ + cursor);
        const std::size_t take = static_cast<std::size_t>(run_end - cursor);
        if (std::memchr(chunk, '\0', take) != nullptr) {
            lease.data_ = base_ + address;
            lease.ok_ = true;
            return lease;
        }
        cursor = run_end;
    }
    lease.Release();
    return lease;
}

bool GuestArena::Map(std::uint32_t addr, std::uint64_t len) {
    return MapRange(addr, len, false);
}

bool GuestArena::MapReserved(std::uint32_t addr, std::uint64_t len) {
    return MapRange(addr, len, true);
}

bool GuestArena::Reserve(std::uint32_t addr, std::uint64_t len) {
    if (!Ok() || len == 0 || addr >= size_ || len > size_ - addr) {
        return false;
    }
    const std::uint64_t page = page_size_;
    const std::uint64_t start = addr & ~(page - 1);
    const std::uint64_t end =
        (static_cast<std::uint64_t>(addr) + len + page - 1) & ~(page - 1);
    if (end > size_) {
        return false;
    }
    const std::unique_lock lock(ranges_mutex_);
    if (ReservedOverlapLocked(start, end)) {
        return false;
    }
    for (const auto& [range_start, range_len] : mapped_) {
        if (range_start < end && start < range_start + range_len) {
            return false;
        }
    }
    reserved_.emplace_back(start, end - start);
    NormalizeRanges(reserved_);
    return true;
}

bool GuestArena::ReservedOverlapLocked(std::uint64_t start, std::uint64_t end) const {
    for (const auto& [range_start, range_len] : reserved_) {
        if (range_start < end && start < range_start + range_len) {
            return true;
        }
    }
    return false;
}

bool GuestArena::MapRange(std::uint32_t addr, std::uint64_t len, bool reserved) {
    if (!Ok() || len == 0 || addr >= size_ || len > size_ - addr) {
        return false;
    }
    const std::uint64_t page = page_size_;
    const std::uint64_t start = addr & ~(page - 1);
    const std::uint64_t end =
        (static_cast<std::uint64_t>(addr) + len + page - 1) & ~(page - 1);
    if (end > size_) {
        return false;
    }
    const std::unique_lock lock(ranges_mutex_);
    if (reserved) {
        bool inside = false;
        for (const auto& [range_start, range_len] : reserved_) {
            if (start >= range_start && end <= range_start + range_len) {
                inside = true;
                break;
            }
        }
        if (!inside) {
            return false;
        }
        for (std::uint64_t index = start / page; index < end / page; ++index) {
            if (pages_[index].load(std::memory_order_acquire) != kPageFree) {
                return false;
            }
        }
    } else if (ReservedOverlapLocked(start, end)) {
        return false;
    }
    // Drop translations of any code that occupied this range before it is rewritable.
    InvalidateJitCacheRange(static_cast<std::uint32_t>(start),
                            static_cast<std::size_t>(end - start));
    void* p = base_ + start;
    if (mprotect(p, static_cast<std::size_t>(end - start), PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    // Announced after the protection changed: a reader that sees a page as
    // mapped must be able to touch it.
    for (std::uint64_t index = start / page; index < end / page; ++index) {
        pages_[index].store(kPageReadWrite, std::memory_order_release);
    }
    // Ranges almost always arrive in increasing order (an image is mapped
    // front to back), so the common case is an append or an extension of the
    // last range. Sorting every range on every map made a loader's many
    // small mappings quadratic.
    const std::uint64_t last_end =
        mapped_.empty() ? 0 : mapped_.back().first + mapped_.back().second;
    if (mapped_.empty() || start > last_end) {
        mapped_.emplace_back(start, end - start);
    } else if (start >= mapped_.back().first) {
        if (end > last_end) {
            mapped_.back().second = end - mapped_.back().first;
        }
    } else {
        mapped_.emplace_back(start, end - start);
        Normalize();
    }
    return true;
}

bool GuestArena::AnyMapped(std::uint32_t addr, std::uint64_t len) const {
    if (len == 0 || addr >= size_ || len > size_ - addr || pages_ == nullptr) {
        return false;
    }
    const std::uint64_t start = addr;
    const std::uint64_t end = start + len;
    const std::uint64_t first = start >> page_shift_;
    const std::uint64_t last = (end - 1) >> page_shift_;
    AcquireReadLock();
    bool mapped = false;
    for (std::uint64_t index = first; index <= last; ++index) {
        const std::uint8_t state = pages_[index].load(std::memory_order_acquire);
        // Same answer IsMapped() gives for one page: a guard page is
        // refused to the guest, so it is not a mapping either.
        if (state != kPageFree && state != kPageGuard) {
            mapped = true;
            break;
        }
    }
    if (!mapped) {
        mapped = ReservedOverlapLocked(start, end);
    }
    ReleaseReadLock();
    return mapped;
}

bool GuestArena::Unmap(std::uint32_t addr, std::uint64_t len) {
    if (!Ok() || len == 0) {
        return false;
    }

    const std::uint64_t page = page_size_;
    const std::uint64_t start = addr & ~(page - 1);
    const std::uint64_t end = (static_cast<std::uint64_t>(addr) + len + page - 1) & ~(page - 1);
    if (end > size_) {
        return false;
    }
    {
        const std::unique_lock lock(ranges_mutex_);
        if (ReservedOverlapLocked(start, end)) {
            return false;
        }

        // Withdrawn before the protection changes, so no reader is told a page is
        // usable while it is already PROT_NONE.
        for (std::uint64_t index = start / page; index < end / page; ++index) {
            pages_[index].store(kPageFree, std::memory_order_release);
        }
        if (mprotect(base_ + start, static_cast<std::size_t>(end - start), PROT_NONE) != 0) {
            return false;
        }
        // Handing the pages back is not bookkeeping. Unmapping a few hundred
        // megabytes of unpacked assets otherwise leaves them resident, because
        // PROT_NONE still keeps the physical pages, and the host's low-memory killer
        // settles on the container. MADV_DONTNEED leaves them reading as zero, which
        // is what Map() promises for a recycled range.
        ::madvise(base_ + start, static_cast<std::size_t>(end - start), MADV_DONTNEED);

        std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
        kept.reserve(mapped_.size() + 1);
        for (const auto& [range_start, range_len] : mapped_) {
            const std::uint64_t range_end = range_start + range_len;
            if (range_end <= start || range_start >= end) {
                kept.emplace_back(range_start, range_len);
                continue;
            }
            if (range_start < start) {
                kept.emplace_back(range_start, start - range_start);
            }
            if (range_end > end) {
                kept.emplace_back(end, range_end - end);
            }
        }
        mapped_.swap(kept);
        // A recycled page must not reuse translations of the code it held before.
        InvalidateJitCacheRange(static_cast<std::uint32_t>(start),
                                static_cast<std::size_t>(end - start));
    }
    return true;
}

bool GuestArena::Protect(std::uint32_t addr, std::uint64_t len, int prot) {
    if (!Ok() || len == 0) {
        return false;
    }
    // Not traced: a startup calls this tens of thousands of times at a few
    // microseconds each, and that many zones drown the trace without saying
    // anything a total would not.
    const std::uint64_t page = page_size_;
    const std::uint64_t start = addr & ~(page - 1);
    const std::uint64_t end = (static_cast<std::uint64_t>(addr) + len + page - 1) & ~(page - 1);
    if (end > size_) {
        return false;
    }
    const std::unique_lock lock(ranges_mutex_);
    if (ReservedOverlapLocked(start, end)) {
        return false;
    }
    // Host protection is the guest's, minus execute: guest instructions are
    // fetched through the JIT's callbacks and never executed by the host, so a
    // page the guest calls executable only has to stay readable.
    constexpr int kProtWrite = 0x2;
    constexpr int kProtExec = 0x4;
    const bool writable = (prot & kProtWrite) != 0;
    const bool accessible = (prot & (0x1 | kProtWrite | kProtExec)) != 0;
    int host = PROT_NONE;
    if (writable) {
        host = PROT_READ | PROT_WRITE;
    } else if (accessible) {
        host = PROT_READ;
    }
    const std::uint8_t state = !accessible ? kPageGuard
                                           : (writable ? kPageReadWrite : kPageReadOnly);
    // How much a state lets a guest do. The numeric order of the states means
    // nothing: read-only is 3 and read-write is 1.
    const auto rank = [](std::uint8_t value) {
        switch (value) {
            case kPageReadWrite:
                return 2;
            case kPageReadOnly:
                return 1;
            default:
                return 0;
        }
    };

    // The kernel answers ENOMEM for a range with a hole in it, and a caller that
    // got zero instead would go on to rely on protection that is not there.
    const std::uint64_t first_index = start / page;
    const std::uint64_t last_index = end / page;
    bool downgrade = false;
    for (std::uint64_t index = first_index; index < last_index; ++index) {
        const std::uint8_t current = pages_[index].load(std::memory_order_relaxed);
        if (current == kPageFree) {
            return false;
        }
        downgrade = downgrade || rank(current) > rank(state);
    }
    // Publication order follows the direction of the change. A reader that sees
    // a page as accessible must be able to touch it, so a range that gains
    // access is announced after the host protection grew. A range that loses it
    // is the other way round: announcing afterwards leaves a window in which the
    // page is already read-only or gone while the table still says a write will
    // work, and a guest thread writing in that window faults in the host instead
    // of the guest.
    std::vector<std::uint8_t> previous;
    if (downgrade) {
        previous.resize(static_cast<std::size_t>(last_index - first_index));
        for (std::uint64_t index = first_index; index < last_index; ++index) {
            const std::uint8_t current = pages_[index].load(std::memory_order_relaxed);
            previous[static_cast<std::size_t>(index - first_index)] = current;
            if (rank(current) > rank(state)) {
                pages_[index].store(state, std::memory_order_relaxed);
            }
        }
    }
    if (mprotect(base_ + start, static_cast<std::size_t>(end - start), host) != 0) {
        // Nothing was actually changed, so the table must not claim it was.
        for (std::size_t index = 0; index < previous.size(); ++index) {
            pages_[first_index + index].store(previous[index], std::memory_order_relaxed);
        }
        return false;
    }
    // Announced after the protection changed: a reader that sees a page as
    // accessible must be able to touch it.
    for (std::uint64_t index = first_index; index < last_index; ++index) {
        pages_[index].store(state, std::memory_order_release);
    }
    return true;
}

std::uint64_t GuestArena::AccessibleEnd(std::uint32_t addr, std::uint64_t limit) const {
    if (pages_ == nullptr || addr >= size_) {
        return 0;
    }
    const std::uint64_t count = size_ / page_size_;
    std::uint64_t index = static_cast<std::uint64_t>(addr) >> page_shift_;
    if (index >= count || pages_[index].load(std::memory_order_acquire) == kPageFree) {
        return 0;
    }
    // A caller that needs one request's worth of bytes must not walk the run of
    // writable pages past it. The guest heap is one such run -- tens of thousands
    // of pages -- and a reader that asked for 4 KiB at a time paid for the whole
    // heap on every read.
    std::uint64_t last = count - 1;
    if (limit != 0 && limit <= size_) {
        const std::uint64_t asked = (limit - 1) >> page_shift_;
        if (asked < last) {
            last = asked;
        }
    }
    while (index <= last) {
        const std::uint8_t state = pages_[index].load(std::memory_order_acquire);
        if (state != kPageReadWrite) {
            break;
        }
        ++index;
    }
    return index * page_size_;
}

bool GuestArena::IsCommitted(std::uint32_t addr, std::uint64_t len) const {
    const std::uint64_t end = static_cast<std::uint64_t>(addr) + len;
    if (len == 0 || end > size_ || pages_ == nullptr) {
        return false;
    }
    const std::uint64_t first = static_cast<std::uint64_t>(addr) >> page_shift_;
    const std::uint64_t last = (end - 1) >> page_shift_;
    for (std::uint64_t index = first; index <= last; ++index) {
        if (pages_[index].load(std::memory_order_acquire) == kPageFree) {
            return false;
        }
    }
    return true;
}

std::vector<std::pair<std::uint32_t, std::uint32_t>> GuestArena::WritableRanges() const {
    std::vector<std::pair<std::uint32_t, std::uint32_t>> ranges;
    if (pages_ == nullptr) {
        return ranges;
    }
    AcquireReadLock();
    const std::uint64_t page_size = page_size_;
    for (const auto& [mapped_start, mapped_len] : mapped_) {
        const std::uint64_t mapped_end = std::min(mapped_start + mapped_len, size_);
        std::uint64_t run_start = 0;
        for (std::uint64_t addr = mapped_start; addr < mapped_end; addr += page_size) {
            const std::uint64_t index = addr >> page_shift_;
            const bool writable =
                pages_[index].load(std::memory_order_acquire) == kPageReadWrite;
            if (writable && run_start == 0) {
                run_start = addr;
            } else if (!writable && run_start != 0) {
                ranges.emplace_back(static_cast<std::uint32_t>(run_start),
                                    static_cast<std::uint32_t>(addr - run_start));
                run_start = 0;
            }
        }
        if (run_start != 0) {
            ranges.emplace_back(static_cast<std::uint32_t>(run_start),
                                static_cast<std::uint32_t>(mapped_end - run_start));
        }
    }
    ReleaseReadLock();
    return ranges;
}

std::uint64_t GuestArena::MappedEnd(std::uint32_t addr) const {
    const std::uint64_t point = addr;
    if (point >= size_) {
        return 0;
    }
    AcquireReadLock();
    auto range = std::upper_bound(mapped_.begin(), mapped_.end(), point,
                                  [](std::uint64_t value,
                                     const std::pair<std::uint64_t, std::uint64_t>& candidate) {
                                      return value < candidate.first;
                                  });
    std::uint64_t end = 0;
    if (range != mapped_.begin()) {
        --range;
        const std::uint64_t range_end = range->first + range->second;
        if (point < range_end) {
            end = range_end;
        }
    }
    ReleaseReadLock();
    return end;
}

void GuestArena::Normalize() { NormalizeRanges(mapped_); }

void GuestArena::NormalizeRanges(
    std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    if (ranges.size() < 2) {
        return;
    }

    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> merged;
    merged.reserve(ranges.size());
    for (const auto& [start, length] : ranges) {
        if (!merged.empty() && start <= merged.back().first + merged.back().second) {
            const std::uint64_t end = start + length;
            const std::uint64_t merged_end = merged.back().first + merged.back().second;
            if (end > merged_end) {
                merged.back().second = end - merged.back().first;
            }
        } else {
            merged.emplace_back(start, length);
        }
    }
    ranges.swap(merged);
}

}  // namespace armbat
