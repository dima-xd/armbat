#include "armbat/debug_core.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_pthread.h"
#include "armbat/log.h"

namespace armbat {
namespace {

constexpr std::size_t kEventRing = 1024;
constexpr std::size_t kTraceRing = 8192;
constexpr std::uint32_t kArmSvc = 0xef000000u | kDebugSvc;
constexpr std::uint32_t kThumbSvc = 0xdf00u | kDebugSvc;

// A patched instruction: what the guest had there, and what the agent asked for.
struct PointEntry {
    DebugPoint point;
    std::uint32_t original = 0;
    std::uint32_t size = 4;
};

GuestArena* g_arena = nullptr;
std::mutex g_lock;
std::vector<PointEntry> g_points;
std::vector<DebugWatch> g_watches;

DebugEvent g_events[kEventRing];
std::uint64_t g_event_count = 0;
DebugTraceEntry g_trace[kTraceRing];
std::uint64_t g_trace_count = 0;

// The stop protocol. `g_stop` is the world state, `g_step_*` a command addressed
// to one parked thread: it runs that many instructions and comes back.
std::mutex g_park_lock;
std::condition_variable g_park_cv;
bool g_stop = false;
std::int32_t g_step_tid = 0;
std::uint32_t g_step_count = 0;
bool g_step_trace = false;
std::uint64_t g_step_done = 0;
int g_parked = 0;
std::vector<std::int32_t> g_parked_tids;

std::atomic<bool> g_stop_requested{false};
std::atomic<bool> g_watch_armed{false};

// --- hardware watchpoints ---------------------------------------------------
//
// Guest memory is the arena, byte for byte, so a page that has to be watched is
// mprotect'ed away and the host fault that follows is the report. This is the only
// way to see an access while fastmem is on: fastmem writes straight into the arena
// and never calls the JIT's memory callbacks.
//
// A fault handler may not lock, allocate or call into anything that does, so the
// state below is plain integers and atomics, and the event is built later, in
// normal context, by DebugRearmWatches().
constexpr int kHwPages = 32;

struct HwPage {
    std::uint32_t page = 0;
    std::uint32_t address = 0;
    std::uint32_t size = 0;
    bool read = false;
    bool write = false;
    bool stop = false;
    // Set by the handler; cleared by the re-arm that turns the fault into an event.
    std::atomic<bool> pending{false};
    // The page faulted a second time after being made readable, which is what a
    // store does and a load cannot: arm64 reports no read/write bit in siginfo.
    std::atomic<bool> stored{false};
    std::uint64_t old_value = 0;
    std::int32_t tid = 0;
};

HwPage g_hw[kHwPages];
std::atomic<int> g_hw_count{0};
std::atomic<bool> g_hw_live{false};
// Copied out of the arena at arm time: the handler cannot ask the arena anything.
std::uintptr_t g_hw_base = 0;
std::uint32_t g_hw_page_size = 0;
// The action this debugger displaced. A guest fault that is not ours still has to
// reach the container's own handler, or a crash turns into a silent hang.
struct sigaction g_hw_previous {};
bool g_hw_installed = false;

// Set by a trap on this thread and consumed by its run loop: the patched
// instruction has to be executed once before the patch goes back.
thread_local bool t_step_pending = false;
thread_local std::uint32_t t_step_address = 0;
thread_local int t_park_depth = 0;
thread_local bool t_in_trap = false;

std::uint32_t PageSize() {
    static const std::uint32_t page = static_cast<std::uint32_t>(::sysconf(_SC_PAGESIZE));
    return page;
}

std::int32_t ThisTid() { return static_cast<std::int32_t>(::gettid()); }

std::uint32_t ReadCode(std::uint32_t address, std::uint32_t size) {
    std::uint32_t value = 0;
    if (g_arena == nullptr || !g_arena->IsMapped(address, size)) {
        return 0;
    }
    std::memcpy(&value, g_arena->Ptr(address), size);
    return value;
}

// Guest code pages are read-only as far as the guest is concerned, and the host
// mirrors that with a real mprotect. Patching therefore has to lift the page
// protection first; the page stays writable afterwards, which is a change a real
// debugger makes too.
bool WriteCode(std::uint32_t address, std::uint32_t value, std::uint32_t size) {
    if (g_arena == nullptr || !g_arena->IsMapped(address, size)) {
        return false;
    }
    const std::uint32_t page = PageSize();
    const std::uint32_t start = address & ~(page - 1);
    g_arena->Protect(start, page, 0x3);
    std::memcpy(g_arena->Ptr(address), &value, size);
    return true;
}

void InvalidateEverywhere(std::uint32_t address, std::uint32_t size) {
    for (const GuestThreadState& thread : LiveGuestThreads()) {
        if (thread.machine != nullptr) {
            thread.machine->InvalidateCacheRange(address, size);
        }
    }
}

void Record(DebugEvent event) {
    event.seq = ++g_event_count;
    event.wall_ms = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    std::memcpy(&g_events[event.seq % kEventRing], &event, sizeof(event));
}

DebugEvent Snapshot(A32Machine& machine, DebugEventKind kind) {
    DebugEvent event;
    event.kind = kind;
    event.tid = ThisTid();
    for (std::size_t index = 0; index < 16; ++index) {
        event.regs[index] = machine.Reg(index);
    }
    event.pc = machine.Reg(15);
    event.sp = machine.Reg(13);
    event.lr = machine.Reg(14);
    event.cpsr = machine.Cpsr();
    event.thumb = (event.cpsr & 0x20u) != 0;
    event.r0 = machine.Reg(0);
    event.r1 = machine.Reg(1);
    event.r2 = machine.Reg(2);
    event.r3 = machine.Reg(3);
    event.r12 = machine.Reg(12);
    // Walking the stack costs a few hundred reads, so it is done for the two
    // kinds a person inspects one at a time. A function trace records hundreds
    // of entries per frame, and its call chain is `pc` plus `lr` anyway.
    if (kind != DebugEventKind::kTracepoint) {
        const std::vector<std::uint32_t> frames = machine.GuestReturnAddresses(event.sp, 0x400);
        for (const std::uint32_t frame : frames) {
            if (event.frame_count == 8) {
                break;
            }
            event.frames[event.frame_count++] = frame;
        }
    }
    return event;
}

PointEntry* FindPoint(std::uint32_t address) {
    for (PointEntry& entry : g_points) {
        if (entry.point.address == address) {
            return &entry;
        }
    }
    return nullptr;
}

// Stops the world from inside a guest thread. Called on a trap, where the thread
// itself is at a safe point and every other thread has to be told to come to one.
void StopWorldFromGuest(A32Machine& self) {
    {
        const std::lock_guard lock(g_park_lock);
        g_stop = true;
    }
    g_stop_requested.store(true, std::memory_order_release);
    for (const GuestThreadState& thread : LiveGuestThreads()) {
        if (thread.machine != nullptr && thread.machine != &self) {
            thread.machine->RequestDebugStop();
        }
    }
}

void RunSteps(A32Machine& machine, std::uint32_t count, bool trace) {
    for (std::uint32_t index = 0; index < count; ++index) {
        const std::uint32_t pc = machine.Reg(15);
        const std::uint32_t lr = machine.Reg(14);
        machine.StepInstruction();
        if (trace) {
            DebugTraceEntry entry;
            entry.pc = pc;
            entry.next = machine.Reg(15);
            entry.lr = lr;
            std::memcpy(&g_trace[g_trace_count % kTraceRing], &entry, sizeof(entry));
            ++g_trace_count;
        }
        // A trap inside a step stops the walk where it happened: the agent asked
        // to see that instruction, not everything after it. The patch is back on
        // and pc is rewound, so the run loop is the one that executes it.
        if (t_in_trap) {
            t_in_trap = false;
            return;
        }
    }
}

bool WatchMatches(const DebugWatch& watch, std::uint32_t address, std::uint32_t size,
                  bool write) {
    if (write ? !watch.write : !watch.read) {
        return false;
    }
    return address < watch.address + watch.size && watch.address < address + size;
}

}  // namespace

void DebugAttachArena(GuestArena* arena) { g_arena = arena; }

bool DebugSlowMemory() {
    static const bool slow = [] {
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get("debug.armbat.slowmem", value) <= 0) {
            return false;
        }
        return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0;
    }();
    return slow;
}

bool DebugTraceMatches(const char* method, const char* signature) {
    // Read once: a property cannot be changed while the process runs, and the
    // matcher sits in front of every guest-to-Java call.
    static const std::string wanted = [] {
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get("debug.armbat.jnitrace", value) <= 0) {
            return std::string();
        }
        return std::string(value);
    }();
    if (wanted.empty() || method == nullptr || signature == nullptr) {
        return false;
    }
    // The property is matched against `name` plus signature, so one word selects
    // a method without selecting every method that shares its name.
    return (std::string(method) + signature).find(wanted) != std::string::npos;
}

void DebugTraceEmit(const std::string& text) {
    ARMBAT_LOG_INFO("Armbat", "jni trace: %s", text.c_str());
}

bool DebugShouldPark(const A32Machine&) {
    return g_stop_requested.load(std::memory_order_relaxed);
}

bool DebugStopRequested() { return g_stop_requested.load(std::memory_order_relaxed); }

void DebugPark(A32Machine& machine) {
    // Only the outermost run parks. A guest call made from inside an SVC handler
    // runs on the same host thread, and parking there would park the thread in
    // the middle of its own call chain.
    if (t_park_depth != 0) {
        return;
    }
    ++t_park_depth;
    const std::int32_t tid = ThisTid();
    std::unique_lock lock(g_park_lock);
    ++g_parked;
    g_parked_tids.push_back(tid);
    g_park_cv.notify_all();
    for (;;) {
        g_park_cv.wait(lock, [&] {
            return !g_stop || (g_step_tid == tid && g_step_count != 0);
        });
        if (!g_stop) {
            break;
        }
        const std::uint32_t count = g_step_count;
        const bool trace = g_step_trace;
        g_step_count = 0;
        lock.unlock();
        RunSteps(machine, count, trace);
        lock.lock();
        ++g_step_done;
        g_park_cv.notify_all();
    }
    g_parked_tids.erase(std::remove(g_parked_tids.begin(), g_parked_tids.end(), tid),
                        g_parked_tids.end());
    --g_parked;
    g_park_cv.notify_all();
    lock.unlock();
    --t_park_depth;
}

bool DebugHandleTrapSvc(A32Machine& machine, std::uint32_t svc) {
    if (svc != kDebugSvc) {
        return false;
    }
    const std::uint32_t pc = machine.Reg(15);
    // Where the svc left pc depends on the fetch width; the address the agent
    // patched is the one that matches, so all three candidates are tried.
    PointEntry* entry = nullptr;
    for (const std::uint32_t candidate : {pc - 2u, pc - 4u, pc}) {
        entry = FindPoint(candidate);
        if (entry != nullptr) {
            break;
        }
    }
    if (entry == nullptr) {
        // Somebody else's svc #0xFD. Not a trap: let the normal dispatcher say so.
        return false;
    }
    const DebugPoint point = entry->point;
    const std::uint32_t original = entry->original;
    const std::uint32_t size = entry->size;

    {
        DebugEvent event = Snapshot(machine, point.trace ? DebugEventKind::kTracepoint
                                                         : DebugEventKind::kBreakpoint);
        event.address = point.address;
        // The record has to name the instruction the agent asked to stop at, not
        // the `svc` that replaced it: pc still points two bytes past the trap.
        event.pc = point.address;
        event.regs[15] = point.address;
        event.thumb = point.thumb;
        Record(event);
    }
    // The guest sees the instruction it was supposed to execute, not the patch:
    // pc goes back to the breakpoint, the original bytes return, and the run loop
    // executes exactly that one instruction before the patch goes back on.
    machine.SetReg(15, point.address);
    WriteCode(point.address, original, size);
    InvalidateEverywhere(point.address, size);
    t_in_trap = true;

    if (!point.trace) {
        // The world stops with pc on the breakpoint, which is what the agent
        // asked to look at. Resuming continues past it: the run loop steps the
        // instruction the patch replaced and puts the patch back afterwards.
        StopWorldFromGuest(machine);
        DebugPark(machine);
    } else if (g_stop_requested.load(std::memory_order_acquire)) {
        // A tracepoint only logs while the world runs. When the world is already
        // stopped the thread parks like any other, and the record waits for it.
        DebugPark(machine);
    }
    t_step_address = point.address;
    t_step_pending = true;
    // Ending the block here is what lets the run loop step outside Run().
    machine.Stop();
    return true;
}

bool DebugTakeStepOver(std::uint32_t* address) {
    if (!t_step_pending) {
        return false;
    }
    t_step_pending = false;
    *address = t_step_address;
    return true;
}

void DebugFinishStepOver(std::uint32_t address) {
    const std::lock_guard lock(g_lock);
    PointEntry* entry = FindPoint(address);
    if (entry == nullptr) {
        return;
    }
    WriteCode(address, entry->point.thumb ? kThumbSvc : kArmSvc, entry->size);
    InvalidateEverywhere(address, entry->size);
}

void DebugNoteAccess(A32Machine& machine, std::uint32_t address, std::uint32_t size, bool write,
                     std::uint64_t value) {
    if (!g_watch_armed.load(std::memory_order_relaxed)) {
        return;
    }
    const std::lock_guard lock(g_lock);
    for (const DebugWatch& watch : g_watches) {
        if (!WatchMatches(watch, address, size, write)) {
            continue;
        }
        DebugEvent event = Snapshot(machine, DebugEventKind::kWatch);
        event.address = address;
        event.size = size;
        event.write = write;
        // NoteAccess runs before the store, so this is the value the guest is
        // about to replace; `value` is what it replaces it with.
        const std::uint64_t mask = size >= 8 ? ~0ull : ((1ull << (size * 8)) - 1ull);
        event.old_value = static_cast<std::uint64_t>(ReadCode(address, size)) & mask;
        event.new_value = write ? (value & mask) : 0;
        Record(event);
        // A logging watch must not park: the point of it is the sequence of
        // accesses, and a parked world trips Android's input watchdog after 5 s.
        if (watch.stop) {
            StopWorldFromGuest(machine);
        }
        return;
    }
}

int DebugRequestStop(int timeout_ms) {
    {
        const std::lock_guard guard(g_park_lock);
        g_stop = true;
    }
    g_stop_requested.store(true, std::memory_order_release);
    for (const GuestThreadState& thread : LiveGuestThreads()) {
        if (thread.machine != nullptr) {
            thread.machine->RequestDebugStop();
        }
    }
    std::unique_lock lock(g_park_lock);
    // Every thread that can reach a boundary is expected to arrive. One that is
    // asleep in futex or read is not going to, and the caller reports it as
    // "not stopped" instead of waiting for a thread that is not running.
    g_park_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] {
        for (const GuestThreadState& thread : LiveGuestThreads()) {
            if (thread.machine == nullptr || !thread.machine->Busy()) {
                continue;
            }
            if (std::find(g_parked_tids.begin(), g_parked_tids.end(), thread.tid) ==
                g_parked_tids.end()) {
                return false;
            }
        }
        return true;
    });
    return g_parked;
}

void DebugResumeAll() {
    {
        const std::lock_guard lock(g_park_lock);
        g_stop = false;
        g_step_tid = 0;
        g_step_count = 0;
    }
    g_stop_requested.store(false, std::memory_order_release);
    g_park_cv.notify_all();
}

bool DebugStepThread(std::int32_t tid, std::uint32_t count, bool trace) {
    std::unique_lock lock(g_park_lock);
    if (!g_stop) {
        return false;
    }
    if (std::find(g_parked_tids.begin(), g_parked_tids.end(), tid) == g_parked_tids.end()) {
        return false;
    }
    const std::uint64_t before = g_step_done;
    g_step_tid = tid;
    g_step_count = count == 0 ? 1 : count;
    g_step_trace = trace;
    g_park_cv.notify_all();
    g_park_cv.wait_for(lock, std::chrono::seconds(5),
                       [&] { return g_step_done != before; });
    return g_step_done != before;
}

bool DebugAddBreakpoint(std::uint32_t address, bool thumb, bool trace, std::string* error) {
    const std::lock_guard lock(g_lock);
    if (FindPoint(address) != nullptr) {
        if (error != nullptr) {
            *error = "a breakpoint is already set at that address";
        }
        return false;
    }
    const std::uint32_t size = thumb ? 2u : 4u;
    if (g_arena == nullptr || !g_arena->IsMapped(address, size)) {
        if (error != nullptr) {
            *error = "that address is not mapped";
        }
        return false;
    }
    PointEntry entry;
    entry.point.address = address;
    entry.point.thumb = thumb;
    entry.point.trace = trace;
    entry.size = size;
    entry.original = ReadCode(address, size);
    if (!WriteCode(address, thumb ? kThumbSvc : kArmSvc, size)) {
        if (error != nullptr) {
            *error = "the code page could not be written";
        }
        return false;
    }
    g_points.push_back(entry);
    InvalidateEverywhere(address, size);
    return true;
}

bool DebugRemoveBreakpoint(std::uint32_t address) {
    const std::lock_guard lock(g_lock);
    for (auto it = g_points.begin(); it != g_points.end(); ++it) {
        if (it->point.address != address) {
            continue;
        }
        WriteCode(address, it->original, it->size);
        InvalidateEverywhere(address, it->size);
        g_points.erase(it);
        return true;
    }
    return false;
}

std::vector<DebugPoint> DebugBreakpoints() {
    const std::lock_guard lock(g_lock);
    std::vector<DebugPoint> points;
    points.reserve(g_points.size());
    for (const PointEntry& entry : g_points) {
        points.push_back(entry.point);
    }
    return points;
}

bool DebugAddWatch(std::uint32_t address, std::uint32_t size, bool on_read, bool on_write,
                   bool stop, std::string* error) {
    if (!DebugSlowMemory()) {
        if (error != nullptr) {
            *error = "watchpoints need debug.armbat.slowmem=1 before the world starts";
        }
        return false;
    }
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        if (error != nullptr) {
            *error = "size must be 1, 2, 4 or 8";
        }
        return false;
    }
    if (g_arena == nullptr || !g_arena->IsMapped(address, size)) {
        if (error != nullptr) {
            *error = "that address is not mapped";
        }
        return false;
    }
    const std::lock_guard lock(g_lock);
    DebugWatch watch;
    watch.address = address;
    watch.size = size;
    watch.read = on_read;
    watch.write = on_write;
    watch.stop = stop;
    g_watches.push_back(watch);
    g_watch_armed.store(true, std::memory_order_release);
    return true;
}

bool DebugRemoveWatch(std::uint32_t address) {
    // A hardware watch lives in the page table as well as in the list, so it is
    // removed by its own function -- which needs the lock the call below releases.
    for (const DebugWatch& watch : DebugWatches()) {
        if (watch.address == address && watch.hardware) {
            return DebugRemoveHardwareWatch(address);
        }
    }
    const std::lock_guard lock(g_lock);
    for (auto it = g_watches.begin(); it != g_watches.end(); ++it) {
        if (it->address != address) {
            continue;
        }
        g_watches.erase(it);
        g_watch_armed.store(!g_watches.empty(), std::memory_order_release);
        return true;
    }
    return false;
}

std::vector<DebugWatch> DebugWatches() {
    const std::lock_guard lock(g_lock);
    return g_watches;
}

// --- hardware watchpoints: the fault side ----------------------------------

void ChainHwFault(int signal, siginfo_t* info, void* context) {
    if (g_hw_installed && g_hw_previous.sa_sigaction != nullptr) {
        g_hw_previous.sa_sigaction(signal, info, context);
        return;
    }
    // Nothing was displaced: behave like a process without a handler, so the fault
    // becomes the container's crash report instead of a silent retry loop.
    struct sigaction fallback {};
    fallback.sa_handler = SIG_DFL;
    ::sigemptyset(&fallback.sa_mask);
    ::sigaction(signal, &fallback, nullptr);
    ::raise(signal);
}

void HwFault(int signal, siginfo_t* info, void* context) {
    if (!g_hw_live.load(std::memory_order_acquire) || info == nullptr ||
        info->si_addr == nullptr) {
        ChainHwFault(signal, info, context);
        return;
    }
    const std::uintptr_t host = reinterpret_cast<std::uintptr_t>(info->si_addr);
    if (host < g_hw_base) {
        ChainHwFault(signal, info, context);
        return;
    }
    const std::uint32_t page =
        static_cast<std::uint32_t>(host - g_hw_base) & ~(g_hw_page_size - 1);
    HwPage* hit = nullptr;
    const int count = g_hw_count.load(std::memory_order_acquire);
    for (int index = 0; index < count; ++index) {
        if (g_hw[index].page == page) {
            hit = &g_hw[index];
            break;
        }
    }
    if (hit == nullptr) {
        ChainHwFault(signal, info, context);
        return;
    }
    if (hit->pending.load(std::memory_order_acquire)) {
        // The page was already readable and faulted again, which only a store can
        // do: that is the direction arm64 refuses to tell us in siginfo.
        hit->stored.store(true, std::memory_order_release);
        g_arena->Protect(page, g_hw_page_size, 0x3);
        return;
    }
    // Readable first: the word has to be read while the page can be read, or the
    // handler faults on its own read and the process dies inside the signal.
    g_arena->Protect(page, g_hw_page_size, 0x1);
    std::uint64_t old = 0;
    std::memcpy(&old, g_arena->Ptr(hit->address), hit->size);
    hit->old_value = old;
    hit->tid = ThisTid();
    hit->pending.store(true, std::memory_order_release);
    // Readable and not writable: a load completes on the retry, a store faults again.
}

bool DebugHardwareWatchesArmed() { return g_hw_live.load(std::memory_order_relaxed); }

void DebugRearmWatches() {
    if (!g_hw_live.load(std::memory_order_relaxed)) {
        return;
    }
    // Building the record needs the register file, and this is the first moment
    // after the fault where taking one is allowed again.
    A32Machine* machine = CurrentGuestMachine();
    const int count = g_hw_count.load(std::memory_order_acquire);
    for (int index = 0; index < count; ++index) {
        HwPage& page = g_hw[index];
        if (!page.pending.load(std::memory_order_acquire)) {
            continue;
        }
        const bool stored = page.stored.load(std::memory_order_acquire);
        // A page also faults on loads the watch never asked about, so the record is
        // only made when the direction that was seen is the one that was requested.
        if (stored ? page.write : page.read) {
            DebugEvent event;
            if (machine != nullptr) {
                event = Snapshot(*machine, DebugEventKind::kWatch);
            }
            event.kind = DebugEventKind::kWatch;
            event.tid = page.tid;
            event.address = page.address;
            event.size = page.size;
            event.write = stored;
            event.old_value = static_cast<std::uint32_t>(page.old_value);
            event.new_value = stored ? ReadCode(page.address, page.size) : 0;
            event.approximate = true;
            Record(event);
            if (page.stop && machine != nullptr) {
                StopWorldFromGuest(*machine);
            }
        }
        page.pending.store(false, std::memory_order_release);
        page.stored.store(false, std::memory_order_release);
        g_arena->Protect(page.page, g_hw_page_size, 0x0);
    }
}

bool DebugAddHardwareWatch(std::uint32_t address, std::uint32_t size, bool on_read, bool on_write,
                           bool stop, std::string* error) {
    if (size != 1 && size != 2 && size != 4 && size != 8) {
        if (error != nullptr) {
            *error = "size must be 1, 2, 4 or 8";
        }
        return false;
    }
    if (!on_read && !on_write) {
        if (error != nullptr) {
            *error = "a watch has to ask for r, w or rw";
        }
        return false;
    }
    if (g_arena == nullptr || !g_arena->Ok()) {
        if (error != nullptr) {
            *error = "no guest arena yet";
        }
        return false;
    }
    if (!g_arena->IsMapped(address, size)) {
        if (error != nullptr) {
            *error = "that address is not mapped";
        }
        return false;
    }
    const std::uint32_t page_size = PageSize();
    const std::uint32_t page = address & ~(page_size - 1);
    const std::lock_guard lock(g_lock);
    const int count = g_hw_count.load(std::memory_order_acquire);
    for (int index = 0; index < count; ++index) {
        if (g_hw[index].page == page) {
            if (error != nullptr) {
                *error = "this page already has a hardware watch; only one fits per page";
            }
            return false;
        }
    }
    if (count == kHwPages) {
        if (error != nullptr) {
            *error = "hardware watches are limited to " + std::to_string(kHwPages) + " pages";
        }
        return false;
    }
    if (!g_hw_installed) {
        struct sigaction action {};
        action.sa_sigaction = &HwFault;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        ::sigemptyset(&action.sa_mask);
        g_hw_base = reinterpret_cast<std::uintptr_t>(g_arena->Base());
        g_hw_page_size = page_size;
        if (::sigaction(SIGSEGV, &action, &g_hw_previous) != 0) {
            if (error != nullptr) {
                *error = "cannot install the fault handler for hardware watches";
            }
            return false;
        }
        g_hw_installed = true;
    }
    HwPage& slot = g_hw[count];
    slot.page = page;
    slot.address = address;
    slot.size = size;
    slot.read = on_read;
    slot.write = on_write;
    slot.stop = stop;
    slot.pending.store(false, std::memory_order_release);
    slot.stored.store(false, std::memory_order_release);
    slot.old_value = 0;
    slot.tid = 0;
    DebugWatch watch;
    watch.address = address;
    watch.size = size;
    watch.read = on_read;
    watch.write = on_write;
    watch.stop = stop;
    watch.hardware = true;
    g_watches.push_back(watch);
    g_hw_count.store(count + 1, std::memory_order_release);
    // Protected last: the handler must find the page before the page can fault.
    g_hw_live.store(true, std::memory_order_release);
    g_arena->Protect(page, page_size, 0x0);
    return true;
}

bool DebugRemoveHardwareWatch(std::uint32_t address) {
    const std::uint32_t page_size = PageSize();
    const std::uint32_t page = address & ~(page_size - 1);
    const std::lock_guard lock(g_lock);
    const int count = g_hw_count.load(std::memory_order_acquire);
    for (int index = 0; index < count; ++index) {
        if (g_hw[index].page != page) {
            continue;
        }
        // Give the page back before it stops being watched, or the guest keeps
        // faulting on a page nothing reports any more.
        g_arena->Protect(page, page_size, 0x3);
        for (int move = index; move + 1 < count; ++move) {
            // Atomics are not assignable, so the slot is filled field by field.
            HwPage& target = g_hw[move];
            const HwPage& source = g_hw[move + 1];
            target.page = source.page;
            target.address = source.address;
            target.size = source.size;
            target.read = source.read;
            target.write = source.write;
            target.stop = source.stop;
            target.pending.store(source.pending.load(std::memory_order_relaxed));
            target.stored.store(source.stored.load(std::memory_order_relaxed));
            target.old_value = source.old_value;
            target.tid = source.tid;
        }
        g_hw_count.store(count - 1, std::memory_order_release);
        if (count - 1 == 0) {
            g_hw_live.store(false, std::memory_order_release);
        }
        for (auto it = g_watches.begin(); it != g_watches.end(); ++it) {
            if (it->address == address && it->hardware) {
                g_watches.erase(it);
                break;
            }
        }
        return true;
    }
    return false;
}

std::vector<DebugEvent> DebugEventsSince(std::uint64_t seq) {
    const std::lock_guard lock(g_lock);
    std::vector<DebugEvent> events;
    const std::uint64_t first = g_event_count >= kEventRing ? g_event_count - kEventRing + 1 : 1;
    for (std::uint64_t index = std::max(seq + 1, first); index <= g_event_count; ++index) {
        events.push_back(g_events[index % kEventRing]);
    }
    return events;
}

std::uint64_t DebugEventSeq() {
    const std::lock_guard lock(g_lock);
    return g_event_count;
}

std::vector<DebugTraceEntry> DebugTraceTake() {
    const std::lock_guard lock(g_lock);
    std::vector<DebugTraceEntry> trace;
    const std::uint64_t first = g_trace_count >= kTraceRing ? g_trace_count - kTraceRing + 1 : 1;
    for (std::uint64_t index = first; index <= g_trace_count; ++index) {
        trace.push_back(g_trace[index % kTraceRing]);
    }
    g_trace_count = 0;
    return trace;
}

}  // namespace armbat
