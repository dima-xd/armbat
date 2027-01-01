#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "armbat/guest_arena.h"
#include "armbat/guest_signal.h"

namespace Dynarmic {
class ExclusiveMonitor;
}

namespace armbat {

// Thin owning wrapper around dynarmic's A32 JIT. Everything 32-bit stays on the
// guest side; the only host-visible state is the register file and the arena.
class A32Machine {
public:
    struct Config {
        // Direct host loads: dynarmic adds the guest address to the arena base
        // and lets the load itself fault. A guest access to a page the container
        // never committed therefore arrives at dynarmic's own SIGSEGV handler,
        // which marks that access site for the callback path and recompiles it,
        // so a miss costs one fault and every later access goes through the
        // container's checks again.
        bool fastmem = true;
        // Guest-visible architecture: ARMv7-A covers the armeabi-v7a target.
        bool enable_vfp = true;
        // Cycle counting keeps guest time, but it costs host calls per block.
        bool cycle_counting = true;
        // Block linking lets a compiled block jump straight to the next one. It
        // is what makes the JIT a JIT: without it every basic block returns to
        // the dispatcher, and a game's inner loops pay that on every iteration.
        bool block_linking = true;
        // LDREX/STREX reservations are process-wide: guest threads share one
        // monitor and each takes its own processor id. The monitor holds one
        // slot per id and indexes it without bounds checks, so it has to be
        // sized for every thread the container can ever hand out.
        static constexpr std::size_t kProcessorLimit = 256;
        std::shared_ptr<Dynarmic::ExclusiveMonitor> exclusive_monitor;
        std::size_t processor_id = 0;
    };

    explicit A32Machine(GuestArena& arena);
    A32Machine(GuestArena& arena, Config config);
    ~A32Machine();

    A32Machine(const A32Machine&) = delete;
    A32Machine& operator=(const A32Machine&) = delete;

    bool LoadCode(std::uint32_t addr, const void* data, std::size_t len);
    void SetSp(std::uint32_t sp);
    std::uint32_t Sp() const;

    // Address a returning function jumps to. The embedder maps a page with
    // `SVC #0` at that address; CallFunction sets LR to it.
    void SetReturnTrap(std::uint32_t addr);

    // Runs guest code at `entry` until it executes SVC, then returns r0.
    std::uint32_t Call(std::uint32_t entry, std::initializer_list<std::uint32_t> args);

    // Same, for real AAPCS functions that return with BX LR.
    std::uint32_t CallFunction(std::uint32_t entry, std::initializer_list<std::uint32_t> args);

    // Same, for a call whose arguments were assembled at runtime (the JNI bridge
    // builds them from a Java signature).
    std::uint32_t CallFunction(std::uint32_t entry, const std::vector<std::uint32_t>& args);

    // Calls guest code from inside an SVC handler. The outer run is suspended in
    // the JIT's host stack, so the register file is saved and restored around the
    // nested run and only r0 is left behind with the result.
    std::uint32_t CallNested(std::uint32_t entry, std::initializer_list<std::uint32_t> args);
    std::uint32_t CallNested(std::uint32_t entry, const std::vector<std::uint32_t>& args);

    // Same, but the interrupted register file is left exactly as it was: a
    // signal handler returns to the code it interrupted instead of producing a
    // value the caller reads.
    std::uint32_t CallNestedPreservingRegisters(std::uint32_t entry,
                                                const std::vector<std::uint32_t>& args);

    // True when the last CallNestedPreservingRegisters run ended in a JIT
    // error (the handler itself faulted or was stopped) instead of returning.
    // A handler that died did not repair the context it was given, so the run
    // that invoked it must not take that context as a successful recovery.
    bool NestedHandlerFailed() const;

    // Called from the JIT's memory callbacks when the arena cannot serve an
    // access. The run then stops at the faulting instruction, and the fault is
    // what the guest's own signal handler is allowed to answer first.
    void NoteMemoryFault(std::uint32_t address, std::uint32_t size, bool write);
    bool HasMemoryFault() const;
    std::uint32_t MemoryFaultAddress() const;
    void ClearMemoryFault();

    // Guest CPSR of the code that is running. A signal context carries it, and
    // the handler's copy decides which instruction set the thread resumes in.
    std::uint32_t Cpsr() const;
    void SetCpsr(std::uint32_t value);

    // Queues a guest signal on this machine's thread. Safe to call from another
    // thread: the pending set is atomic and the JIT is halted through its own
    // halt flag, which RunJit sees at the next slice boundary. A signal that is
    // still queued from the same sender is not queued twice: a timer's counts an
    // overrun instead, as in the kernel.
    void RequestSignal(const GuestSignalInfo& signal);

    // Takes the lowest queued signal of `set` off the queue; signal 0 when none
    // of them is queued.
    GuestSignalInfo TakePendingSignal(std::uint64_t set);

    // True while at least one deliverable guest signal is queued on this machine.
    bool HasPendingSignal() const;

    // Signal delivery is outgoing from the machine: a handler is running and
    // must finish before another thread starts using the same borrowed context.
    void BeginSignalDelivery();
    void EndSignalDelivery();
    bool SignalDeliveryActive() const;

    // The blocked set of this thread, one bit per signal (bit 0 is signal 1), as
    // rt_sigprocmask and rt_sigsuspend maintain it. A blocked signal stays
    // queued instead of being dropped: the suspend/resume protocol of a
    // stop-the-world collector is a thread that blocks everything, acks, and
    // then waits for the resume signal to become deliverable inside sigsuspend.
    std::uint64_t BlockedSignals() const;
    // The queued set minus the blocked one: the signals a delivery would run
    // right now. A wait that is parked when one of them arrives has to decide
    // whether the guest's action asks for the wait to be restarted.
    std::uint64_t PendingSignals() const;
    void SetBlockedSignals(std::uint64_t mask);

    // Monotonic counter that RequestSignal bumps. A thread that suspends on a
    // signal reads it first and then sleeps on it: a signal queued between the
    // two cannot be missed, which is what a collector's resume protocol needs.
    // False when `timeout_nanoseconds`, forever if negative, ran out first.
    std::uint32_t SignalTicket() const;
    bool WaitForSignal(std::uint32_t ticket, std::int64_t timeout_nanoseconds = -1);

    // The function RunJit and the SVC entry call when a signal is pending. It
    // runs on the owning thread at a point where the register file is complete.
    using SafePointHandler = std::function<void(A32Machine&)>;
    void SetSafePointHandler(SafePointHandler handler);
    void CopySafePointHandlerFrom(const A32Machine& other);
    void RunSafePoint();

    // Runs a clone()d guest thread: the register file is the parent's exactly as
    // the kernel left it, while the stack, the TLS base and the entry point are
    // the new thread's own. Called once per thread, on that thread's host
    // thread; returns when the thread executes its exit syscall.
    std::uint32_t EnterClonedThread(const std::array<std::uint32_t, 16>& regs,
                                    std::uint32_t entry, std::uint32_t sp, std::uint32_t tls,
                                    bool thumb);

    // Prepares a machine whose guest thread has exited to run another one. The
    // translated code is kept on purpose: a thread that lives for a few
    // milliseconds spends nearly all of that time translating the same library
    // code the thread before it already translated, and a Unity worker pool
    // hands the same processor slot from one short-lived thread to the next.
    // Everything a thread leaves behind -- register file, halt flags, nesting
    // depth, queued signals -- is dropped, so the next thread starts as if the
    // machine had just been built.
    void ResetForThread();

    // Instruction set of the code that is running now. A cloned thread resumes
    // in the same one, so clone() has to tell the caller.
    bool Thumb() const;

    // True while guest code is running on this machine, i.e. while the caller is
    // inside one of its callbacks. A call back into a guest image from there has
    // to go through CallNested: dynarmic refuses to re-enter a running Jit.
    bool Executing() const;

    // Whether the JIT of this machine is running anywhere, on any thread. Only
    // for diagnostics: a machine must not be re-entered even when it is busy on
    // another thread, which is exactly what this shows.
    bool Busy() const;

    // Host thread that is running this machine, 0 when idle. Diagnostics only.
    std::uint32_t BusyThread() const;

    // Index this machine owns in the shared exclusive monitor. Every guest thread
    // needs a distinct one, and the container hands the index back when the
    // thread exits.
    std::uint32_t ProcessorId() const;

    // Name of the HLE handler currently running on this machine, null when the
    // guest itself is executing. Diagnostics only: a hang inside a host call
    // and a hang inside guest code look identical from the outside otherwise.
    void SetHleCall(const char* name);
    const char* HleCallName() const;

    // Milliseconds the host call named by HleCallName has been running, 0 when
    // the guest is executing or the name was set by something that does not
    // time itself. Diagnostics only: with the name it turns "the main thread is
    // somewhere in the platform" into "it has been in this call for 41 seconds".
    std::uint64_t HleCallMillis() const;

    // Stops the current run: the JIT returns from Call/CallFunction.
    void Stop();

    // Asks the run on this machine to come to a boundary so the debugger can
    // look at it. Same mechanism as a signal: an atomic flag the JIT re-reads
    // where a block hands control back.
    void RequestDebugStop();

    // Executes exactly one guest instruction. Only valid while the machine is not
    // running, which is the case inside the debugger's park.
    void StepInstruction();

    // Handles SVC #n with n != 0. Handlers are tried in registration order;
    // the first one that returns true wins. SVC #0 is the Linux syscall ABI and
    // is handled like any other number. Returning false aborts the run with an
    // "unhandled SVC" error.
    using SvcHandler = std::function<bool(std::uint32_t svc, A32Machine& machine)>;
    void AddSvcHandler(SvcHandler handler);

    // Reuses every handler installed on another machine. Guest threads are
    // separate machines, and they must trap into the same HLE table and the same
    // syscall dispatcher.
    void CopySvcHandlersFrom(const A32Machine& other);

    std::uint32_t Reg(std::size_t index) const;
    // Direct register file of the running Jit, or null without guest code.
    std::uint32_t* CurrentRegs();

    // Flushes the running code cache so the next fetch reports the guest pc
    // (see RequestGuestSample). Diagnostic only.
    void SampleNow();

    // Return addresses on the guest stack from `sp` up to `scan_bytes` later.
    // Only words that point into a loaded image and are preceded by a call are
    // kept, which turns a raw stack dump into a call chain.
    std::vector<std::uint32_t> GuestReturnAddresses(std::uint32_t sp,
                                                    std::uint32_t scan_bytes) const;

    void SetReg(std::size_t index, std::uint32_t value);

    // Reads one guest word, for diagnostics that run when the machine is stopped.
    bool ReadGuestWord(std::uint32_t address, std::uint32_t* value) const;

    // Guest thread pointer. ARMv7 code reads it with `mrc p15, 0, rX, c13, c0, 3`
    // and writes TPIDRURW through c13, c0, 2; the machine services both from this
    // value, so bionic-style TLS access works without running bionic.
    void SetTlsBase(std::uint32_t base);
    std::uint32_t TlsBase() const;

    // Guest cycles retired since the last ResetStats() (one tick ~= one instruction).
    std::uint64_t RetiredTicks() const;
    void ResetStats();

    // Calls that reached the host memory callbacks instead of fastmem.
    std::uint64_t CallbackReads() const;
    std::uint64_t CallbackWrites() const;

    const std::string& LastError() const;
    // Forgets the previous fault. CallFunction does not clear it, so a caller
    // that runs several independent entries must do it itself.
    void ClearError();
    std::string LastHaltReasonName() const;

    // Which system call this thread entered last, and how many it has made.
    // A thread stuck somewhere reports the same count twice, and the number
    // names the call it is blocked in.
    void NoteSyscall(std::uint32_t number);
    std::uint32_t LastSyscall() const;
    std::uint64_t SyscallCount() const;

    void InvalidateCacheRange(std::uint32_t addr, std::size_t len);
    void ClearCache();

    // Settings this machine was built with, so a guest thread can create its own
    // machine with the same behaviour and a shared exclusive monitor.
    const Config& Settings() const;

    // Address of the return trap installed with SetReturnTrap(), 0 if none.
    std::uint32_t ReturnTrap() const;

    // Caps how many guest cycles one run may retire. A watchdog, not a normal
    // control path: the JIT stops with a cycle-count halt when the budget is gone.
    void SetTickBudget(std::uint64_t ticks);

private:
    struct Impl;
    friend void InvalidateJitCacheRange(std::uint32_t addr, std::size_t len);
    std::unique_ptr<Impl> impl_;
};

// Drops translations covering a guest address range on every machine.
void InvalidateJitCacheRange(std::uint32_t addr, std::size_t len);

// The machine running guest code on this thread, or null when this thread is not
// inside guest code. A callback that Java makes into a guest image has to use
// this machine: a Jit belongs to the thread that is running it.
A32Machine* CurrentGuestMachine();

}  // namespace armbat
