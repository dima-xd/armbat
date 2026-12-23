#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace armbat {

class A32Machine;
struct GuestSignalInfo;
// Diagnostics: where every live guest thread is, as "tid pc=0x........ hle=name".
// A thread that never makes another import looks identical to a spinning one in
// the call trail; this shows the program counter and the host call it is in.
std::vector<std::string> GuestThreadLocations();

// One live guest thread as the debug channel reports it. Taken without stopping
// the thread: this is a snapshot of a machine that keeps running, so a value can
// be one instruction old. Saying so is better than a dump that looks exact.
struct GuestThreadState {
    std::int32_t tid = 0;
    // The machine this thread runs guest code on. A debugger needs it to halt one
    // thread and to read its registers; diagnostics that only print never do.
    A32Machine* machine = nullptr;
    std::uint32_t pc = 0;
    std::uint32_t sp = 0;
    std::uint32_t lr = 0;
    std::uint32_t cpsr = 0;
    std::uint32_t thread_pointer = 0;
    // Host call the thread is inside, null while it runs guest code.
    const char* hle = nullptr;
    std::uint64_t hle_millis = 0;
    bool busy = false;
    // Asleep in a call that waits by nature: parked, not stalled.
    bool blocked = false;
    std::uint32_t syscall = 0;
    std::uint64_t syscalls = 0;
    std::uint64_t ticks = 0;
};

// The same table as GuestThreadLocations, for a machine reader.
std::vector<GuestThreadState> LiveGuestThreads();

// Diagnostics: return addresses on the stack of the live guest thread with this
// host tid, as " lib+0x... lib+0x...". Empty when the thread is not in the
// table. The lookup and the walk happen with the table locked, so a thread that
// is exiting cannot free its machine under the walk.
std::string GuestStackFramesForTid(std::uint32_t tid, std::uint32_t sp, std::uint32_t reach);

// The same table, for threads the container starts itself: on the bionic path a
// clone() becomes a host thread here rather than through the guest pthread
// runtime, and a thread missing from the table is invisible to every dump.
void RegisterLiveGuestThread(A32Machine& machine);
void UnregisterLiveGuestThread(A32Machine& machine);

// The machine of the live thread with this host tid, or null. Signals target a
// thread, and a thread is only reachable through this table.
A32Machine* FindLiveGuestThread(std::uint32_t tid);

// Queues `signal` on every machine this host tid owns. A thread can own two --
// the container's machine and one attached for a borrowed context -- and only
// one of them is running it, so a pending bit set on the other is never read.
void RequestSignalForThread(std::uint32_t tid, const GuestSignalInfo& signal);

// Whether the machine that runs this host tid now blocks `signal`.
bool GuestThreadBlocks(std::uint32_t tid, int signal);

// The thread a signal sent to the whole process runs on: one that is in guest
// code and does not block it, `preferred` if it can be. With none the signal
// waits on `preferred`.
std::uint32_t GuestThreadFor(std::uint32_t preferred, int signal);

}  // namespace armbat
