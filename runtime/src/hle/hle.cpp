#include "armbat/hle.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include "armbat/a32_machine.h"
#include "armbat/frame_diagnostics.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_memory.h"
#include "armbat/log.h"
#include "armbat/trace.h"

namespace armbat {
namespace {

constexpr std::uint32_t kStubSize = 8;
constexpr std::uint32_t kPageSize = 4096;
constexpr std::uint32_t kSvcEncoding = 0xEF000000u;  // SVC #imm24
constexpr std::uint32_t kBxLr = 0xE12FFF1Eu;

// SVC immediate used by the platform shim libraries, whose trampolines pass the
// address of their own name in r12 instead of a registration index.
constexpr std::uint32_t kDispatchByNameSvc = 0xFFFEu;

// HLE data cells live above the stub page: stubs need a few pages at most, and
// keeping them clear of it means a growing function table never collides with
// an already handed-out variable address.
constexpr std::uint32_t kDataBaseOffset = 0x200000;
// The data area runs from 0x01000000 to the heap at 0x02000000, i.e. sixteen
// megabytes. It used to be the strip between the stub page and the trap page,
// which is one megabyte -- and an application that maps a whole asset through
// AAsset_getBuffer hands over half a megabyte at a time, so the strip ran dry
// during asset loading and every later allocation answered null. What lives in
// here is what the guest is told it owns: strings, array copies, asset buffers.
// The end must stay at 0x02000000 exactly: the guest heap hands out its first
// allocations from that address, and an overlap lets a pool buffer land on an
// early heap object of the guest (this froze Minecraft's sound path with a
// corrupted vtable pointer when the region size was typed as 0x1200000).
constexpr std::uint32_t kDataRegionSize = 0x1000000;

// The trap page sits one megabyte above the stub page and ends the stub region;
// the data area begins above it.
constexpr std::uint32_t kStubRegionLimit = 0x100000;

}  // namespace

HleCall::HleCall(A32Machine& machine, GuestArena& arena)
    : machine_(machine), arena_(arena), regs_(machine.CurrentRegs()) {}

std::uint32_t HleCall::Arg(std::size_t index) const {
    if (index < 4) {
        return regs_ != nullptr ? regs_[index] : machine_.Reg(index);
    }
    const std::uint32_t sp = regs_ != nullptr ? regs_[13] : machine_.Reg(13);
    const std::uint32_t slot = sp + static_cast<std::uint32_t>(4 * (index - 4));
    std::uint32_t value = 0;
    if (!arena_.IsMapped(slot, sizeof(value))) {
        return 0;
    }
    std::memcpy(&value, arena_.Ptr(slot), sizeof(value));
    return value;
}

void HleCall::Return(std::uint32_t value) {
    if (regs_ != nullptr) {
        regs_[0] = value;
    } else {
        machine_.SetReg(0, value);
    }
}

std::uint32_t HleCall::ErrnoCell() const {
    // Slot 2 of the thread pointer block, as bionic lays it out.
    return machine_.TlsBase() + 8;
}

void HleCall::ReturnPair(std::uint32_t first, std::uint32_t second) {
    if (regs_ != nullptr) {
        regs_[0] = first;
        regs_[1] = second;
        return;
    }
    machine_.SetReg(0, first);
    machine_.SetReg(1, second);
}

void HleCall::ReturnQuad(std::uint32_t r0, std::uint32_t r1, std::uint32_t r2,
                         std::uint32_t r3) {
    if (regs_ != nullptr) {
        regs_[0] = r0;
        regs_[1] = r1;
        regs_[2] = r2;
        regs_[3] = r3;
        return;
    }
    machine_.SetReg(0, r0);
    machine_.SetReg(1, r1);
    machine_.SetReg(2, r2);
    machine_.SetReg(3, r3);
}

bool HleCall::CopyIn(std::uint32_t address, void* destination, std::size_t length) const {
    if (length != 0 && !arena_.IsMapped(address, length)) {
        return false;
    }
    if (length != 0) {
        std::memcpy(destination, arena_.Ptr(address), length);
    }
    return true;
}

bool HleCall::CopyOut(std::uint32_t address, const void* source, std::size_t length) {
    if (length != 0 && !arena_.IsMapped(address, length)) {
        return false;
    }
    if (length != 0) {
        std::memcpy(arena_.Ptr(address), source, length);
    }
    return true;
}

bool HleCall::CopyWithin(std::uint32_t destination, std::uint32_t source, std::size_t length) {
    if (length == 0) {
        return true;
    }
    if (!arena_.IsMapped(destination, length) || !arena_.IsMapped(source, length)) {
        return false;
    }
    std::memmove(arena_.Ptr(destination), arena_.Ptr(source), length);
    return true;
}

bool HleCall::CompareWithin(std::uint32_t left, std::uint32_t right, std::size_t length,
                            int* result) {
    if (length == 0) {
        *result = 0;
        return true;
    }
    if (!arena_.IsMapped(left, length) || !arena_.IsMapped(right, length)) {
        return false;
    }
    *result = std::memcmp(arena_.Ptr(left), arena_.Ptr(right), length);
    return true;
}

bool HleCall::Fill(std::uint32_t address, std::uint8_t value, std::size_t length) {
    if (length != 0 && !arena_.IsMapped(address, length)) {
        return false;
    }
    if (length != 0) {
        std::memset(arena_.Ptr(address), value, length);
    }
    return true;
}

bool HleCall::Zero(std::uint32_t address, std::size_t length) {
    return Fill(address, 0, length);
}

bool HleCall::ReadString(std::uint32_t address, std::size_t max_length, bool require_terminator,
                         std::string& out) const {
    out.clear();
    out.reserve(std::min<std::size_t>(max_length, 256));

    // Ask about one contiguous mapping at a time and let memchr scan inside it.
    // Checking every byte separately took a shared lock and a range lookup per
    // character, which made strlen the most expensive import in the runtime.
    std::uint64_t cursor = address;
    std::size_t left = max_length;
    while (left != 0) {
        if (cursor > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        const std::uint64_t run_end = arena_.MappedEnd(static_cast<std::uint32_t>(cursor));
        if (run_end == 0 || run_end <= cursor) {
            return false;
        }
        const std::size_t take =
            static_cast<std::size_t>(std::min<std::uint64_t>(run_end - cursor, left));
        const char* chunk = reinterpret_cast<const char*>(arena_.Ptr(static_cast<std::uint32_t>(cursor)));
        if (const void* terminator = std::memchr(chunk, '\0', take)) {
            out.append(chunk, static_cast<const char*>(terminator) - chunk);
            return true;
        }
        out.append(chunk, take);
        cursor += take;
        left -= take;
    }
    return !require_terminator;
}

bool HleCall::ReadCString(std::uint32_t address, std::string& out, std::size_t max_length) const {
    return ReadString(address, max_length, true, out);
}

bool HleCall::ReadCStringWindow(std::uint32_t address, std::size_t max_length,
                                std::string& out) const {
    return ReadString(address, max_length, false, out);
}

bool HleCall::CStringLength(std::uint32_t address, std::uint64_t& length) const {
    length = 0;
    std::uint64_t cursor = address;
    while (cursor <= std::numeric_limits<std::uint32_t>::max()) {
        const std::uint64_t run_end = arena_.MappedEnd(static_cast<std::uint32_t>(cursor));
        if (run_end == 0 || run_end <= cursor) {
            return false;
        }
        const std::size_t take = static_cast<std::size_t>(run_end - cursor);
        const char* chunk = reinterpret_cast<const char*>(arena_.Ptr(static_cast<std::uint32_t>(cursor)));
        const void* terminator = std::memchr(chunk, '\0', take);
        if (terminator != nullptr) {
            length += static_cast<const char*>(terminator) - chunk;
            return true;
        }
        length += take;
        cursor += take;
    }
    return false;
}

std::byte* HleCall::Mapped(std::uint32_t address, std::size_t length) {
    if (length != 0 && !arena_.IsMapped(address, length)) {
        return nullptr;
    }
    return reinterpret_cast<std::byte*>(arena_.Ptr(address));
}

GuestArena::ReadLease HleCall::Lease(std::uint32_t address, std::uint64_t length) {
    return arena_.Lease(address, length);
}

GuestArena::ReadLease HleCall::LeaseString(std::uint32_t address,
                                           std::uint64_t max_length) {
    return arena_.LeaseString(address, max_length);
}

GuestArena::ReadLease HleCall::LockForRead() { return arena_.LockForRead(); }

struct HleRegistry::DispatchGate {
    static constexpr std::uint64_t kClosed = 1ull << 63;
    std::mutex mutex;
    std::condition_variable idle;
    std::atomic<std::uint64_t> state{0};

    bool Enter() {
        std::uint64_t current = state.load(std::memory_order_acquire);
        for (;;) {
            if ((current & kClosed) != 0) {
                return false;
            }
            if (state.compare_exchange_weak(current, current + 1, std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
                return true;
            }
        }
    }

    void Leave() {
        const std::uint64_t previous = state.fetch_sub(1, std::memory_order_acq_rel);
        if (previous != (kClosed | 1)) {
            return;
        }
        {
            const std::lock_guard lock(mutex);
        }
        idle.notify_all();
    }

    void CloseAndWait() {
        std::uint64_t current = state.load(std::memory_order_relaxed);
        while ((current & kClosed) == 0) {
            if (state.compare_exchange_weak(current, current | kClosed, std::memory_order_acq_rel,
                                            std::memory_order_relaxed)) {
                break;
            }
        }
        std::unique_lock lock(mutex);
        idle.wait(lock, [this] {
            return (state.load(std::memory_order_acquire) & ~kClosed) == 0;
        });
    }
};

HleRegistry::HleRegistry(A32Machine& machine, GuestArena& arena, std::uint32_t stub_base)
    : machine_(machine),
      arena_(arena),
      stub_base_(stub_base),
      dispatch_gate_(std::make_shared<DispatchGate>()) {}

HleRegistry::~HleRegistry() {
    CloseDispatch();
    ShutdownOpensles(*this);
}

void HleRegistry::CloseDispatch() {
    if (dispatch_gate_ != nullptr) {
        dispatch_gate_->CloseAndWait();
    }
}

void HleRegistry::Add(std::string name, HleFunction function) {
    const auto existing = by_name_.find(name);
    if (existing != by_name_.end()) {
        functions_[existing->second] = std::move(function);
        names_[existing->second] = std::move(name);
        return;
    }
    by_name_.emplace(name, static_cast<std::uint32_t>(functions_.size()));
    names_.push_back(std::move(name));
    functions_.push_back(std::move(function));
}

std::uint32_t HleRegistry::Resolve(std::string_view name) const {
    const auto data = data_by_name_.find(std::string(name));
    if (data != data_by_name_.end()) {
        return data->second;
    }
    const auto it = by_name_.find(std::string(name));
    if (it == by_name_.end()) {
        return 0;
    }
    return stub_base_ + it->second * kStubSize;
}

std::uint32_t HleRegistry::AllocateData(std::uint32_t size) {
    if (size == 0) {
        size = 4;
    }
    size = (size + 15u) & ~15u;
    const std::lock_guard lock(data_mutex_);

    // Released blocks are reused first. The strings the JNI bridge hands to the
    // guest are short-lived and numerous, and a bump allocator alone runs the
    // few hundred kilobytes between the stubs and the trap page dry during
    // startup.
    std::size_t best = data_free_.size();
    for (std::size_t i = 0; i < data_free_.size(); ++i) {
        if (data_free_[i].size >= size &&
            (best == data_free_.size() || data_free_[i].size < data_free_[best].size)) {
            best = i;
        }
    }
    if (best != data_free_.size()) {
        const std::uint32_t address = data_free_[best].address;
        if (data_free_[best].size > size) {
            data_free_[best].address += size;
            data_free_[best].size -= size;
        } else {
            data_free_.erase(data_free_.begin() + static_cast<std::ptrdiff_t>(best));
        }
        data_live_[address] = size;
        return address;
    }

    if (data_cursor_ == 0) {
        data_cursor_ = stub_base_ + kDataBaseOffset;
    }
    const std::uint32_t address = data_cursor_;
    const std::uint32_t end = address + size;
    // The data area cannot grow past the heap, and silently handing out zero
    // turns into a null string in the guest. A block that does not fit is not
    // necessarily absurd: a 4K screen handed over as a jint[] is 32 MiB, and
    // the strip here is fourteen. The guest's mmap window is the only region
    // with room for one; the address-space manager keeps it clear of the
    // mappings the guest makes itself.
    if (end > stub_base_ + kDataRegionSize && memory_ != nullptr) {
        const std::uint32_t mapped = memory_->Anonymous(size);
        if (mapped != 0) {
            data_live_[mapped] = size;
            data_mapped_.insert(mapped);
            return mapped;
        }
    }
    if (end > stub_base_ + kDataRegionSize) {
        ARMBAT_LOG_ERROR("Armbat",
                            "hle data area is exhausted (%u bytes carved, asked %u)",
                            data_cursor_ - stub_base_ - kDataBaseOffset, size);
        return 0;
    }

    for (std::uint32_t page = address & ~(kPageSize - 1); page < end; page += kPageSize) {
        if (!arena_.IsMapped(page, kPageSize) && !arena_.Map(page, kPageSize)) {
            return 0;
        }
    }
    data_cursor_ = end;
    data_live_[address] = size;
    return address;
}

void HleRegistry::ReleaseData(std::uint32_t address) {
    if (address == 0) {
        return;
    }
    const std::lock_guard lock(data_mutex_);
    const auto live = data_live_.find(address);
    if (live == data_live_.end()) {
        return;
    }
    const std::uint32_t size = live->second;
    data_live_.erase(live);

    // A block from the mmap window goes back to the address-space manager: it
    // is a range the guest's own mmap must be able to use again, not a hole in
    // the data strip.
    if (data_mapped_.erase(address) != 0) {
        if (memory_ != nullptr) {
            memory_->ReleaseAnonymous(address, size);
        }
        return;
    }

    std::size_t at = 0;
    while (at < data_free_.size() && data_free_[at].address < address) {
        ++at;
    }
    data_free_.insert(data_free_.begin() + static_cast<std::ptrdiff_t>(at), DataBlock{address, size});
    if (at + 1 < data_free_.size() &&
        data_free_[at].address + data_free_[at].size == data_free_[at + 1].address) {
        data_free_[at].size += data_free_[at + 1].size;
        data_free_.erase(data_free_.begin() + static_cast<std::ptrdiff_t>(at + 1));
    }
    if (at > 0 && data_free_[at - 1].address + data_free_[at - 1].size == data_free_[at].address) {
        data_free_[at - 1].size += data_free_[at].size;
        data_free_.erase(data_free_.begin() + static_cast<std::ptrdiff_t>(at));
    }
}

std::uint32_t HleRegistry::AddData(std::string name, std::uint32_t size) {
    const std::uint32_t address = AllocateData(size);
    if (address != 0) {
        data_by_name_[std::move(name)] = address;
    }
    return address;
}

bool HleRegistry::Prepare(std::string* error) {
    if (functions_.empty()) {
        return true;
    }

    const std::uint32_t bytes = static_cast<std::uint32_t>(functions_.size()) * kStubSize;
    // The stubs grow up from stub_base_ and must stop short of the trap page.
    // If the table ever outgrows that gap, the two would overlap silently, so
    // refuse to start instead.
    if (bytes > kStubRegionLimit) {
        if (error) {
            *error = "too many HLE imports: the stub table would overwrite the data area";
        }
        return false;
    }
    const std::uint32_t pages = (bytes + kPageSize - 1) / kPageSize;
    if (!arena_.IsMapped(stub_base_, pages * kPageSize) &&
        !arena_.Map(stub_base_, pages * kPageSize)) {
        if (error) *error = "cannot map the HLE stub page";
        return false;
    }

    for (std::uint32_t i = 0; i < functions_.size(); ++i) {
        const std::uint32_t code[2] = {kSvcEncoding | (i + 1), kBxLr};
        std::memcpy(arena_.Ptr(stub_base_ + i * kStubSize), code, sizeof(code));
    }

    // Per-function counters for the graphics census, sized once the table is
    // known. A function registered after this point is simply not counted.
    if (counts_size_ < functions_.size()) {
        counts_ = std::make_unique<std::atomic<std::uint32_t>[]>(functions_.size());
        for (std::size_t i = 0; i < functions_.size(); ++i) {
            counts_[i].store(0, std::memory_order_relaxed);
        }
        counts_size_ = functions_.size();
    }
    census_kinds_.resize(functions_.size());
    for (std::size_t i = 0; i < functions_.size(); ++i) {
        const std::string& name = names_[i];
        if (name.rfind("gl", 0) == 0 || name.rfind("egl", 0) == 0) {
            census_kinds_[i] = name == "eglSwapBuffers" ? 2 : 1;
        } else {
            census_kinds_[i] = 0;
        }
    }

    if (!handler_installed_) {
        const std::shared_ptr<DispatchGate> gate = dispatch_gate_;
        machine_.AddSvcHandler([this, gate](std::uint32_t svc, A32Machine& machine) {
            if (!gate->Enter()) {
                return false;
            }
            struct Depart {
                DispatchGate* gate;
                ~Depart() { gate->Leave(); }
            } depart{gate.get()};
            return Dispatch(svc, machine);
        });
        handler_installed_ = true;
    }
    return true;
}

void HleRegistry::Record(std::uint32_t index, std::uint32_t pc, bool jni) const {
    static thread_local const std::int32_t thread = ::gettid();
    const std::uint64_t slot = recent_index_.fetch_add(1, std::memory_order_relaxed);
    RecentCall& entry = recent_[slot % kRecentCount];
    entry.thread = thread;
    entry.pc = pc;
    entry.index = index;
    entry.jni = jni;
}

void HleRegistry::RecordJniCall(std::uint32_t index, std::uint32_t pc) {
    Record(index, pc, true);
}

std::string HleRegistry::DescribeRecent(const RecentCall& entry) const {
    char text[128];
    if (entry.jni) {
        std::snprintf(text, sizeof(text), "jni#%u@0x%08x", entry.index, entry.pc);
    } else if (entry.index < names_.size()) {
        std::snprintf(text, sizeof(text), "%s@0x%08x", names_[entry.index].c_str(), entry.pc);
    } else {
        std::snprintf(text, sizeof(text), "#%u@0x%08x", entry.index, entry.pc);
    }
    return text;
}

std::vector<std::string> HleRegistry::RecentFunctions(std::int32_t thread) const {
    const std::uint64_t total = recent_index_.load(std::memory_order_relaxed);
    const std::uint64_t count = std::min<std::uint64_t>(total, kRecentCount);
    const std::uint64_t start = total - count;
    std::vector<std::string> out;
    for (std::uint64_t i = start; i < total; ++i) {
        const RecentCall& entry = recent_[i % kRecentCount];
        if (entry.thread != thread) {
            continue;
        }
        out.push_back(DescribeRecent(entry));
    }
    return out;
}

std::vector<std::string> HleRegistry::RecentFunctions() const {
    const std::uint64_t total = recent_index_.load(std::memory_order_relaxed);
    const std::uint64_t count = std::min<std::uint64_t>(total, kRecentCount);
    const std::uint64_t start = total - count;
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = start; i < total; ++i) {
        out.push_back(DescribeRecent(recent_[i % kRecentCount]));
    }
    return out;
}

std::vector<std::string> HleRegistry::ThreadTails(std::size_t per_thread) const {
    const std::uint64_t total = recent_index_.load(std::memory_order_relaxed);
    const std::uint64_t count = std::min<std::uint64_t>(total, kRecentCount);
    struct Tail {
        std::string text;
        std::size_t count = 0;
    };
    std::vector<std::pair<std::int32_t, Tail>> tails;
    for (std::uint64_t i = count; i > 0; --i) {
        const RecentCall& entry = recent_[(total - i) % kRecentCount];
        Tail* tail = nullptr;
        for (auto& candidate : tails) {
            if (candidate.first == entry.thread) {
                tail = &candidate.second;
                break;
            }
        }
        if (tail == nullptr) {
            tails.push_back({entry.thread, Tail{}});
            tail = &tails.back().second;
        }
        if (tail->count >= per_thread) {
            continue;
        }
        ++tail->count;
        tail->text += " " + DescribeRecent(entry);
    }
    std::vector<std::string> out;
    out.reserve(tails.size());
    for (auto& entry : tails) {
        out.push_back(std::to_string(entry.first) + ":" + entry.second.text);
    }
    return out;
}

namespace {

std::atomic<HleRegistry*> g_diagnostics_registry{nullptr};

}  // namespace

void SetDiagnosticRegistry(HleRegistry* registry) {
    g_diagnostics_registry.store(registry, std::memory_order_release);
}

std::string GraphicsCallSummary() {
    HleRegistry* const registry = g_diagnostics_registry.load(std::memory_order_acquire);
    return registry != nullptr ? registry->CallSummary() : std::string();
}

std::uint32_t GraphicCallCount(const char* name) {
    HleRegistry* const registry = g_diagnostics_registry.load(std::memory_order_acquire);
    return registry != nullptr ? registry->CallCount(name) : 0;
}

std::vector<std::string> RecentCallsOfThread(std::int32_t thread, std::size_t count) {
    HleRegistry* const registry = g_diagnostics_registry.load(std::memory_order_acquire);
    if (registry == nullptr) {
        return {};
    }
    std::vector<std::string> calls = registry->RecentFunctions(thread);
    if (calls.size() > count) {
        calls.erase(calls.begin(), calls.end() - static_cast<std::ptrdiff_t>(count));
    }
    return calls;
}

bool LogAllowed(const char* category, unsigned limit) {
    static std::mutex mutex;
    static std::unordered_map<std::string, unsigned> counts;
    const std::lock_guard lock(mutex);
    const unsigned count = ++counts[category];
    return count <= limit;
}

bool HleRegistry::Dispatch(std::uint32_t svc, A32Machine& machine) {
    // A platform shim library exports one trampoline per API symbol: it puts the
    // address of its own name into r12 and traps here. That keeps the shim
    // independent of registration order, which is what lets the same prebuilt
    // library serve every guest.
    if (svc == kDispatchByNameSvc) {
        const std::uint32_t name_address = machine.Reg(12);
        const std::size_t slot =
            (static_cast<std::size_t>(name_address) * 2654435761u >> 8) & (kNameCacheSlots - 1);
        const std::uint64_t cached = name_cache_[slot].load(std::memory_order_acquire);
        if (static_cast<std::uint32_t>(cached >> 32) == name_address) {
            const std::uint32_t value = static_cast<std::uint32_t>(cached);
            if (value != 0) {
                if (value == 0xFFFFFFFFu) {
                    // A name the container does not implement: the shim gets a
                    // zero answer, and the fact is already in the log.
                    machine.SetReg(0, 0);
                    return true;
                }
                return DispatchIndex(value - 1, machine);
            }
        }

        HleCall call(machine, arena_);
        std::string name;
        if (!call.ReadCString(name_address, name, 256) || name.empty()) {
            ARMBAT_LOG_ERROR("Armbat",
                                "hle: unreadable name pointer 0x%08x", name_address);
            machine.SetReg(0, 0);
            return true;
        }
        std::uint64_t packed = 0;
        {
            const std::lock_guard lock(name_cache_mutex_);
            const auto it = by_name_.find(name);
            if (it == by_name_.end()) {
                // The library exports the whole Android API, the container
                // implements a subset. An unimplemented call returns zero instead
                // of faulting, and names itself once so the gap is visible in the
                // log.
                if (LogAllowed(("hle-missing:" + name).c_str(), 1)) {
                    ARMBAT_LOG_WARN("Armbat", "hle: unimplemented %s",
                                        name.c_str());
                }
                packed = (static_cast<std::uint64_t>(name_address) << 32) | 0xFFFFFFFFu;
                name_cache_[slot].store(packed, std::memory_order_release);
                machine.SetReg(0, 0);
                return true;
            }
            packed = (static_cast<std::uint64_t>(name_address) << 32) |
                     static_cast<std::uint64_t>(it->second + 1);
            name_cache_[slot].store(packed, std::memory_order_release);
        }
        return DispatchIndex(static_cast<std::uint32_t>(packed) - 1, machine);
    }

    const std::uint32_t index = svc - 1;
    if (index >= functions_.size()) {
        return false;
    }
    return DispatchIndex(index, machine);
}

bool HleRegistry::DispatchIndex(std::uint32_t index, A32Machine& machine) {
    const std::string& hle_name = names_[index];
#if defined(ARMBAT_TRACY)
    // One zone per platform call, named after the import; graphics calls are
    // included so the GL/EGL stream appears on the timeline.
    ARMBAT_ZONE_IF("hle", true);
    ARMBAT_ZONE_RENAME_IF(armbat_zone, hle_name.c_str(), hle_name.size());
#endif
    HleCall call(machine, arena_);
    last_index_.store(index, std::memory_order_relaxed);
    for (std::size_t i = 0; i < 4; ++i) {
        last_args_[i].store(call.Arg(i), std::memory_order_relaxed);
    }
    Record(index, machine.Reg(14), false);
    machine.SetHleCall(names_[index].c_str());
    CensusCall(index);
    const bool graphics =
        frame::HleTraceEnabled() &&
        (hle_name.rfind("gl", 0) == 0 || hle_name.rfind("egl", 0) == 0);
    const bool watch = graphics && hle_name != "glGetError" && hle_name != "eglGetError";
    std::uint32_t watched[8] = {};
    if (watch) {
        for (std::size_t i = 0; i < 8; ++i) {
            watched[i] = call.Arg(i);
        }
    }
    functions_[index](call);
    machine.SetHleCall(nullptr);
    if (watch) {
        frame::ObserveGraphicsCall(hle_name.c_str(), watched, 8, call.Arg(0));
    }
    return true;
}

// The graphics entry points are forwarded silently, so the log cannot say how
// far rendering got. The first call of every gl*/egl* name is reported, and
// buffer swaps are counted once per five seconds. The count is a relaxed
// increment of a per-function atomic: this runs on every draw.
void HleRegistry::CensusCall(std::uint32_t index) const {
    if (counts_ == nullptr || index >= counts_size_ || index >= census_kinds_.size()) {
        return;
    }
    const std::uint8_t kind = census_kinds_[index];
    if (kind == 0) {
        return;
    }
    const std::uint32_t count = counts_[index].fetch_add(1, std::memory_order_relaxed) + 1;
    if (count == 1) {
        ARMBAT_LOG_INFO("Armbat", "gfx: first %s", names_[index].c_str());
        return;
    }
    if (kind == 2 && (count <= 3 || count % 60 == 0)) {
        ARMBAT_LOG_INFO("Armbat", "gfx: eglSwapBuffers %u", count);
    }
}

std::string HleRegistry::CallSummary() const {
    static const char* kInteresting[] = {
        "glCreateProgram", "glCreateShader", "glShaderSource", "glCompileShader",
        "glAttachShader", "glLinkProgram", "glUseProgram", "glDeleteProgram",
        "glDeleteShader", "glGetProgramiv", "glGetShaderiv", "glGetActiveUniform",
        "glGetUniformLocation", "glDrawElements", "glDrawArrays", "eglSwapBuffers",
        // Textures: an engine that renders a frame but never creates a texture
        // is waiting on artwork it never got, and the counters are the only
        // evidence a silent skip leaves behind.
        "glGenTextures", "glTexImage2D", "glTexSubImage2D", "glCompressedTexImage2D",
        "glCompressedTexSubImage2D",
        "glBindTexture", "glDeleteTextures"};
    std::string out;
    for (const char* name : kInteresting) {
        const auto it = by_name_.find(name);
        if (it == by_name_.end() || counts_ == nullptr || it->second >= counts_size_) {
            continue;
        }
        const std::uint32_t count = counts_[it->second].load(std::memory_order_relaxed);
        if (count == 0) {
            continue;
        }
        if (!out.empty()) {
            out += ' ';
        }
        out += name;
        out += '=';
        out += std::to_string(count);
    }
    return out;
}

std::uint32_t HleRegistry::CallCount(const char* name) const {
    const auto it = by_name_.find(name);
    if (it == by_name_.end() || counts_ == nullptr || it->second >= counts_size_) {
        return 0;
    }
    return counts_[it->second].load(std::memory_order_relaxed);
}

std::string HleRegistry::LastFunctionName() const {
    const std::uint32_t index = last_index_.load(std::memory_order_relaxed);
    if (index >= names_.size()) {
        return {};
    }
    return names_[index];
}

std::array<std::uint32_t, 4> HleRegistry::LastFunctionArgs() const {
    std::array<std::uint32_t, 4> args{};
    for (std::size_t i = 0; i < args.size(); ++i) {
        args[i] = last_args_[i].load(std::memory_order_relaxed);
    }
    return args;
}

namespace {
std::uint32_t g_last_abort = 0;
}

void NoteGuestAbort(std::uint32_t return_address) { g_last_abort = return_address; }
std::uint32_t LastGuestAbort() { return g_last_abort; }


}  // namespace armbat

