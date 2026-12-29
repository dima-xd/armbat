// Revival profiler: where the render thread's CPU time goes.
//
// While files/rio_prof exists, a timer that counts the thread's own CPU time
// interrupts it every millisecond and notes the host address; one in eight
// notes the top of the guest stack as well. Every 20 s the notes are named and
// logged: "self" is the function that was running, "incl" the functions it was
// running for. Nothing is installed while the file is absent.
#include <dlfcn.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_modules.h"
#include "armbat/log.h"

namespace armbat {

void RioDrawReport(int frames);  // guest_gles.cpp
extern std::atomic<bool> g_rio_draw_notes;
extern std::atomic<bool> g_rio_compact;
extern std::atomic<bool> g_rio_ring;
extern std::atomic<std::uint32_t> g_rio_pictures;
extern std::atomic<std::uint64_t> g_rio_compact_before;
extern std::atomic<std::uint64_t> g_rio_compact_after;
extern std::atomic<std::uint32_t> g_rio_compact_draws;

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxSamples = 24000;
constexpr std::size_t kMaxStacks = kMaxSamples / 8;
constexpr std::size_t kStackWords = 700;

struct Sample {
    std::uintptr_t pc;
    std::uintptr_t lr;
    const char* hle;
};
struct Stack {
    std::uint32_t words[kStackWords];
};

Sample* g_samples = nullptr;
Stack* g_stacks = nullptr;
std::atomic<std::size_t> g_count{0};
std::atomic<std::size_t> g_stack_count{0};
std::atomic<A32Machine*> g_machine{nullptr};

// Interrupts the render thread itself. Only plain loads, stores and one system
// call that answers an error for a bad address.
void OnTick(int, siginfo_t*, void* context) {
    A32Machine* const machine = g_machine.load(std::memory_order_acquire);
    const std::size_t index = g_count.load(std::memory_order_relaxed);
    if (machine == nullptr || index >= kMaxSamples) {
        return;
    }
    const auto& state = static_cast<const ucontext_t*>(context)->uc_mcontext;
    g_samples[index] = {static_cast<std::uintptr_t>(state.pc),
                        static_cast<std::uintptr_t>(state.regs[30]), machine->HleCallName()};
    if (index % 8 == 0) {
        const std::size_t slot = g_stack_count.load(std::memory_order_relaxed);
        if (slot < kMaxStacks) {
            Stack& stack = g_stacks[slot];
            stack.words[0] = machine->Reg(14);
            iovec to{&stack.words[1], sizeof(stack) - 4};
            iovec from{const_cast<void*>(machine->HostAddress(machine->Reg(13))), sizeof(stack) - 4};
            const int saved = errno;
            if (::syscall(SYS_process_vm_readv, ::getpid(), &to, 1, &from, 1, 0) > 0) {
                g_stack_count.store(slot + 1, std::memory_order_release);
            }
            errno = saved;
        }
    }
    g_count.store(index + 1, std::memory_order_release);
}

std::string FlagPath(const char* name) {
    char cmdline[256] = {};
    if (FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
        std::fread(cmdline, 1, sizeof(cmdline) - 1, f);
        std::fclose(f);
    }
    std::string package(cmdline);
    if (const auto colon = package.find(':'); colon != std::string::npos) {
        package.resize(colon);
    }
    return "/data/data/" + package + "/files/" + name;
}

// "lib+0x1234 (Function+0x56)" -> "Function", or the address when it has no name.
std::string FunctionOf(std::uint32_t guest) {
    std::string text = DescribeGuestAddress(guest);
    const auto open = text.find('(');
    const auto close = text.rfind("+0x");
    if (open != std::string::npos && close != std::string::npos && close > open) {
        return text.substr(open + 1, close - open - 1);
    }
    return text;
}

std::string HostName(std::uintptr_t pc) {
    Dl_info info{};
    if (::dladdr(reinterpret_cast<void*>(pc), &info) == 0 || info.dli_fname == nullptr) {
        return "?";
    }
    const char* slash = std::strrchr(info.dli_fname, '/');
    std::string name = slash != nullptr ? slash + 1 : info.dli_fname;
    if (info.dli_sname != nullptr) {
        name += std::string("!") + info.dli_sname;
    } else if (name.find("armbat_jni") != std::string::npos) {
        char offset[32];  // to be named from the unstripped build
        std::snprintf(offset, sizeof(offset), "!0x%llx",
                      static_cast<unsigned long long>((pc - reinterpret_cast<std::uintptr_t>(info.dli_fbase)) & ~15ull));
        name += offset;
    }
    return name;
}

void Log(const char* kind, const std::map<std::string, int>& counts, double total, int limit) {
    std::vector<std::pair<int, std::string>> order;
    for (const auto& [name, count] : counts) {
        order.emplace_back(count, name);
    }
    std::sort(order.rbegin(), order.rend());
    for (const auto& [count, name] : order) {
        if (limit-- <= 0) {
            break;
        }
        ARMBAT_LOG_INFO("RioProf", "%s %5.2f%% %s", kind, 100.0 * count / total, name.substr(0, 200).c_str());
    }
}

bool g_wall = false;
void Report(A32Machine* machine, int frames) {
    const std::size_t count = g_count.load(std::memory_order_acquire);
    const std::size_t stacks = g_stack_count.load(std::memory_order_acquire);
    if (count == 0 || frames == 0) {
        return;
    }
    std::map<std::uint32_t, std::string> names;
    const auto named = [&](std::uint32_t pc) -> const std::string& {
        std::string& name = names[pc];
        if (name.empty()) {
            name = FunctionOf(pc);
        }
        return name;
    };
    std::map<std::string, int> self;
    std::map<std::string, int> kinds;
    std::map<std::string, int> own;   // our own library by address, whole, to be named from the unstripped build (tools/bot/own.py)
    for (std::size_t i = 0; i < count; ++i) {
        const Sample& sample = g_samples[i];
        const std::uint64_t location = machine->LocationOfHostPc(sample.pc);
        if (location > 1) {
            ++self[named(static_cast<std::uint32_t>(location) & ~1u)];
            ++kinds["game code"];
        } else if (location == 1) {
            ++self["[emulator] entry and memory routines"];
            ++kinds["emulator routines"];
        } else {
            const std::string host = HostName(sample.pc);
            const std::string call = sample.hle != nullptr ? sample.hle : "-";
            ++self["[host] " + call + " in " + host];
            ++kinds["host: " + host.substr(0, host.find('!'))];
            if (const auto at = host.find("armbat_jni.so!0x"); at != std::string::npos) {
                ++own[host.substr(at + 16)];
            }
        }
    }
    // Hidden functions have no name, and the nearest name before them is somebody else's ("isInDeepWater" 7 %, 29 Dec: a few lines that cost nothing).
    // "from" lists every function by where it begins, found by its push {..., lr}. A caller counts only when its call really leads to the function below it.
    std::map<std::uint32_t, std::uint32_t> starts;
    const auto start = [&](std::uint32_t pc) {
        std::uint32_t& at = starts[pc];
        if (at != 0) return at;
        at = pc;
        std::uint32_t word = 0;
        for (std::uint32_t a = pc & ~3u, n = 0; n < 6000 && machine->ReadGuestWord(a, &word); a -= 4, ++n) {
            if ((word & 0xffff4000u) == 0xe92d4000u || word == 0xe52de004u) { at = a; break; }
        }
        return at;
    };
    std::map<std::string, int> from;
    for (std::size_t i = 0; i < stacks; ++i) {
        std::set<std::uint32_t> seen;
        std::uint32_t below = 0;
        for (const std::uint32_t word : g_stacks[i].words) {
            const std::uint32_t back = word & ~1u;
            std::uint32_t call = 0;
            if ((back & 3u) != 0 || !IsGuestModuleAddress(back) || !machine->ReadGuestWord(back - 4, &call)) continue;
            const bool direct = ((call >> 24) & 0x0fu) == 0x0bu;
            if (!direct && (call & 0x0ffffff0u) != 0x012fff30u && (call & 0x0ff0f000u) != 0x0590f000u) continue;
            if (direct && below != 0) {
                const std::uint32_t to = back + 4 + static_cast<std::uint32_t>(static_cast<std::int32_t>(call << 8) >> 6);
                if (to > below || below - to > 32) continue;   // some set up a register or two before they push
            }
            below = start(back);
            seen.insert(below);
        }
        for (const std::uint32_t at : seen) ++from[DescribeGuestAddress(at)];
    }
    std::map<std::string, int> inclusive;
    for (std::size_t i = 0; i < stacks; ++i) {
        std::set<std::string> seen;
        for (const std::uint32_t word : g_stacks[i].words) {
            const std::uint32_t target = word & ~1u;
            std::uint32_t call = 0;
            if (IsGuestModuleAddress(target) && machine->ReadGuestWord(target - 4, &call) &&
                ((call >> 24) & 0x0fu) == 0x0bu) {
                seen.insert(named(target));
            } else if (IsGuestModuleAddress(target) && (call & 0x0ffffff0u) == 0x012fff30u) {
                seen.insert(named(target));
            }
        }
        for (const std::string& name : seen) {
            ++inclusive[name];
        }
    }
    ARMBAT_LOG_INFO("RioProf", "%zu samples over %d frames: %.2f ms of %s a frame", count, frames,
                    static_cast<double>(count) / frames, g_wall ? "time" : "CPU");
    Log("kind", kinds, static_cast<double>(count), 12);
    std::string line;
    for (const auto& [offset, hits] : own) {
        line += " " + offset + ":" + std::to_string(hits);
        if (line.size() > 180) {
            ARMBAT_LOG_INFO("RioProf", "own%s", line.c_str());
            line.clear();
        }
    }
    ARMBAT_LOG_INFO("RioProf", "own%s", line.c_str());
    Log("self", self, static_cast<double>(count), 160);
    Log("incl", inclusive, static_cast<double>(std::max<std::size_t>(stacks, 1)), 40);
    Log("from", from, static_cast<double>(std::max<std::size_t>(stacks, 1)), 220);
}

}  // namespace

// Called by the render thread after each presented frame.
void RioProfFrame(A32Machine* machine) {
    static const std::string flag = FlagPath("rio_prof");
    static const std::string draws_flag = FlagPath("rio_draws");          // with rio_prof: what each draw copies
    static const std::string stock_flag = FlagPath("rio_nocompact");      // draws as the game sends them
    static Clock::time_point checked{};
    static Clock::time_point began{};
    static timer_t timer{};
    static bool running = false;
    static int frames = 0;
    g_rio_pictures.fetch_add(1, std::memory_order_relaxed);
    static const std::string ring_flag = FlagPath("rio_noring");          // gathered draws are copied by the driver, as before
    if (machine == nullptr || !machine->IdleHere()) {
        return;
    }
    const auto now = Clock::now();
    ++frames;
    if (now - checked > std::chrono::seconds(2)) {
        checked = now;
        struct stat info {};
        const bool wanted = ::stat(flag.c_str(), &info) == 0;
        g_rio_ring.store(::stat(ring_flag.c_str(), &info) != 0, std::memory_order_relaxed);
        g_rio_compact.store(::stat(stock_flag.c_str(), &info) != 0, std::memory_order_relaxed);
        if (wanted && !running) {
            if (g_samples == nullptr) {
                g_samples = new Sample[kMaxSamples];
                g_stacks = new Stack[kMaxStacks];
            }
            struct sigaction action {};
            action.sa_sigaction = OnTick;
            action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
            ::sigaction(SIGPROF, &action, nullptr);
            sigset_t unblock;
            ::sigemptyset(&unblock);
            ::sigaddset(&unblock, SIGPROF);
            ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
            struct sigevent event {};
            event.sigev_notify = SIGEV_THREAD_ID;
            event.sigev_signo = SIGPROF;
            event.sigev_notify_thread_id = ::gettid();
            // "wall" in the file: the clock on the wall instead, so what the thread waits for shows up as well (29 Dec: 15 ms a picture, 4 of them work)
            char how[8] = {}; if (std::FILE* f = std::fopen(flag.c_str(), "r")) { if (std::fscanf(f, "%7s", how) != 1) how[0] = 0; std::fclose(f); }
            g_wall = how[0] == 'w';
            if (::timer_create(g_wall ? CLOCK_MONOTONIC : CLOCK_THREAD_CPUTIME_ID, &event, &timer) == 0) {
                running = true;
                g_count.store(0);
                g_stack_count.store(0);
                g_machine.store(machine, std::memory_order_release);
                const itimerspec every{{0, 1000000}, {0, 1000000}};
                ::timer_settime(timer, 0, &every, nullptr);
                began = now;
                frames = 0;
                ARMBAT_LOG_INFO("RioProf", "profiling");
            }
        } else if (!wanted && running) {
            ::timer_delete(timer);
            g_machine.store(nullptr);
            g_rio_draw_notes.store(false);
            running = false;
            ARMBAT_LOG_INFO("RioProf", "stopped");
        }
    }
    if (running && now - began > std::chrono::seconds(20)) {
        g_machine.store(nullptr, std::memory_order_release);
        // Every other window looks at the draws instead: hashing what they copy would show up in the times.
        if (g_rio_draw_notes.load()) {
            RioDrawReport(frames);
            g_rio_draw_notes.store(false);
        } else {
            Report(machine, frames);
            const double kb = 1024.0 * std::max(frames, 1);
            ARMBAT_LOG_INFO("RioProf", "compact: %.0f draws a frame, %.0f KB instead of %.0f",
                            static_cast<double>(g_rio_compact_draws.exchange(0)) / std::max(frames, 1),
                            g_rio_compact_after.exchange(0) / kb, g_rio_compact_before.exchange(0) / kb);
            struct stat info {};
            g_rio_draw_notes.store(::stat(draws_flag.c_str(), &info) == 0);
        }
        g_count.store(0);
        g_stack_count.store(0);
        g_machine.store(machine, std::memory_order_release);
        began = Clock::now();
        frames = 0;
    }
}

}  // namespace armbat
