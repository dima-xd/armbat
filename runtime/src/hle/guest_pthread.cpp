#include "armbat/guest_pthread.h"

#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_signal.h"
#include "armbat/log.h"
#include "armbat/trace.h"

namespace armbat {
namespace {

struct LiveGuestThread {
    std::int32_t tid = 0;
    A32Machine* machine = nullptr;
};

ARMBAT_LOCKABLE(std::mutex, g_live_mutex);
std::vector<LiveGuestThread> g_live;

}  // namespace

void RegisterLiveGuestThread(A32Machine& machine) {
    {
        const std::lock_guard lock(g_live_mutex);
        g_live.push_back(LiveGuestThread{static_cast<std::int32_t>(::gettid()), &machine});
    }
    // A thread created before the container installed the wakeup handler, or one
    // that inherited the signal blocked, could never be broken out of a syscall.
    UnblockGuestSignalWakeup();
}

namespace {

// With g_live_mutex held.
A32Machine* FindLiveLocked(std::uint32_t tid) {
    // A host thread can own more than one machine: the container's own and one
    // attached for a borrowed context. Only one of them is running the thread,
    // and the other still names it through the tid captured at registration, so
    // the order of the table must not decide which one a caller gets: an idle
    // machine answers every mask question with zero and never consumes a
    // pending bit.
    for (const LiveGuestThread& entry : g_live) {
        // The machine records the thread that is actually running it, which is
        // more reliable than the tid captured at registration: the main thread's
        // machine is created on whichever loader thread opened the archive.
        if (entry.machine->BusyThread() == tid) {
            return entry.machine;
        }
    }
    for (const LiveGuestThread& entry : g_live) {
        if (static_cast<std::uint32_t>(entry.tid) == tid) {
            return entry.machine;
        }
    }
    return nullptr;
}

}  // namespace

A32Machine* FindLiveGuestThread(std::uint32_t tid) {
    const std::lock_guard lock(g_live_mutex);
    return FindLiveLocked(tid);
}

void RequestSignalForThread(std::uint32_t tid, const GuestSignalInfo& signal) {
    const std::lock_guard lock(g_live_mutex);
    // The same thread, every machine it owns. Reading BusyThread and then
    // picking one machine races with the thread finishing a call and entering
    // its other machine, and a collector waits for an ack it never gets; the
    // bit left on the idle machine costs nothing.
    for (const LiveGuestThread& entry : g_live) {
        if (entry.machine->BusyThread() == tid ||
            static_cast<std::uint32_t>(entry.tid) == tid) {
            entry.machine->RequestSignal(signal);
        }
    }
}

bool GuestThreadBlocks(std::uint32_t tid, int signal) {
    const std::lock_guard lock(g_live_mutex);
    const A32Machine* const machine = FindLiveLocked(tid);
    return machine != nullptr && (machine->BlockedSignals() >> (signal - 1) & 1) != 0;
}

std::uint32_t GuestThreadFor(std::uint32_t preferred, int signal) {
    std::uint32_t found = 0;
    const std::lock_guard lock(g_live_mutex);
    for (const LiveGuestThread& entry : g_live) {
        const std::uint32_t busy = entry.machine->BusyThread();
        if (busy == 0 || (entry.machine->BlockedSignals() >> (signal - 1) & 1) != 0) {
            continue;
        }
        if (busy == preferred) {
            return preferred;
        }
        if (found == 0) {
            found = busy;
        }
    }
    return found != 0 ? found : preferred;
}

void UnregisterLiveGuestThread(A32Machine& machine) {
    const std::lock_guard lock(g_live_mutex);
    for (auto it = g_live.begin(); it != g_live.end(); ++it) {
        if (it->machine == &machine) {
            g_live.erase(it);
            return;
        }
    }
}

std::string GuestStackFramesForTid(std::uint32_t tid, std::uint32_t sp, std::uint32_t reach) {
    const std::lock_guard lock(g_live_mutex);
    for (const LiveGuestThread& entry : g_live) {
        if (static_cast<std::uint32_t>(entry.tid) != tid) {
            continue;
        }
        std::string frames;
        for (std::uint32_t address : entry.machine->GuestReturnAddresses(sp, reach)) {
            frames += " " + DescribeGuestAddress(address);
            if (frames.size() > 300) {
                break;
            }
        }
        return frames;
    }
    return std::string();
}

// A call that waits on purpose is not a stall: the thread is idle, and the dump
// marks it as such instead of calling it out. The names come from both the HLE
// table (pthread_*, sockets) and the kernel's syscall labels, because since the
// kernel started naming its handlers a waiting thread can show either.
bool WaitsByName(const char* name) {
    static constexpr const char* kWaiting[] = {
        "pthread_cond_wait", "pthread_cond_timedwait", "pthread_join", "sem_wait",
        "usleep",            "futex",                    "nanosleep",    "clock_nanosleep",
        "epoll_wait",        "epoll_pwait",              "poll",         "ppoll",
        "select",            "pselect6",                 "read",         "recv",
        "recvfrom",          "recvmsg",                  "accept",       "accept4",
        "rt_sigtimedwait",
    };
    for (const char* waiting : kWaiting) {
        if (std::strcmp(name, waiting) == 0) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> GuestThreadLocations() {
    const std::lock_guard lock(g_live_mutex);
    std::vector<std::string> out;
    out.reserve(g_live.size() + 1);
    unsigned parked = 0;
    for (const LiveGuestThread& entry : g_live) {
        const char* hle = entry.machine->HleCallName();
        // A thread asleep in a documented blocking call is not a symptom, so it
        // is marked instead of dropped: a thread missing from this dump reads as
        // "not running", and that is a different story from "waiting".
        const bool blocked = hle != nullptr && WaitsByName(hle);
        if (blocked) {
            ++parked;
        }
        // A platform call that has already run for seconds is the shape of every
        // startup hang this container has had: the guest is not spinning, it is
        // waiting on the host. The duration belongs next to the name, and a call
        // past three seconds is called out so a log can be read without a clock.
        // A waiting call is left out: it is already marked, and its age is not a
        // stall - the futex dump reports those with their stacks.
        const std::uint64_t hle_ms = entry.machine->HleCallMillis();
        char elapsed[40];
        elapsed[0] = '\0';
        if (hle != nullptr && !blocked && hle_ms >= 1000) {
            std::snprintf(elapsed, sizeof(elapsed), " (%.1fs%s)",
                          static_cast<double>(hle_ms) / 1000.0,
                          hle_ms >= 3000 ? ", slow" : "");
        }
        char line[288];
        std::snprintf(line, sizeof(line), "tid %d pc=%s hle=%s%s busy=%d syscall=%u%s",
                      entry.tid,
                      DescribeGuestAddress(entry.machine->Reg(15)).c_str(),
                      hle != nullptr ? hle : "-", elapsed, entry.machine->Busy() ? 1 : 0,
                      entry.machine->LastSyscall(), blocked ? " (blocked)" : "");
        out.emplace_back(line);
        // A busy thread outside HLE is inside guest code: the register line
        // names where it is, and the stack names how it got there. Without this
        // a hang in native code has no call chain to read.
        if (!blocked && hle == nullptr && entry.machine->Busy()) {
            const std::uint32_t sp = entry.machine->Reg(13);
            std::string frames;
            int named = 0;
            for (std::uint32_t address : entry.machine->GuestReturnAddresses(sp, 0x4000)) {
                frames += " " + DescribeGuestAddress(address);
                if (++named == 24) {
                    break;
                }
            }
            if (!frames.empty()) {
                out.emplace_back("tid " + std::to_string(entry.tid) + " frames:" + frames);
            }
        }
    }
    char total[64];
    std::snprintf(total, sizeof(total), "(%zu live, %u blocked)", g_live.size(), parked);
    out.emplace_back(total);
    return out;
}

std::vector<GuestThreadState> LiveGuestThreads() {
    const std::lock_guard lock(g_live_mutex);
    std::vector<GuestThreadState> out;
    out.reserve(g_live.size());
    for (const LiveGuestThread& entry : g_live) {
        A32Machine& machine = *entry.machine;
        GuestThreadState state;
        state.tid = entry.tid;
        state.machine = entry.machine;
        state.pc = machine.Reg(15);
        state.sp = machine.Reg(13);
        state.lr = machine.Reg(14);
        state.cpsr = machine.Cpsr();
        state.thread_pointer = machine.TlsBase();
        state.hle = machine.HleCallName();
        state.hle_millis = machine.HleCallMillis();
        state.busy = machine.Busy();
        state.blocked = state.hle != nullptr && WaitsByName(state.hle);
        state.syscall = machine.LastSyscall();
        state.syscalls = machine.SyscallCount();
        state.ticks = machine.RetiredTicks();
        out.push_back(state);
    }
    return out;
}

}  // namespace armbat
