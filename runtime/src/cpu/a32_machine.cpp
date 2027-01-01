#include "armbat/a32_machine.h"
#include "armbat/crash_handler.h"
#include "armbat/debug_core.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_signal.h"
#include "armbat/hle.h"
#include "armbat/trace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <android/log.h>

#include "armbat/log.h"
#include <ctime>
#include <climits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <functional>
#include <optional>
#include <vector>

#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/config.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/exclusive_monitor.h>

namespace armbat {
namespace {

using Dynarmic::A32::CoprocReg;
using Dynarmic::A32::VAddr;
using Dynarmic::HaltReason;

// Guest code ends with SVC #0; the callback halts the JIT, so LR is never used
// to unwind. Kept as a distinct value so a stray return is detectable.
constexpr VAddr kSentinelLr = 0xFFFFFFF0u;
constexpr std::uint32_t kUserModeCpsr = 0x00000010u;
constexpr std::uint32_t kThumbBit = 0x00000020u;
constexpr std::uint32_t kFirstRealTimeSignal = 32;

// Which machine is running guest code on this thread. A Java method the guest
// called can reach native code again, and that callback belongs to the machine
// of the thread that made the call: a Jit is owned by one OS thread, never
// shared. Null means "this thread is not inside guest code".
thread_local A32Machine* t_current_machine = nullptr;

struct RunningMachine {
    A32Machine* previous;
    std::atomic<std::uint32_t>* owner_tid;
    std::uint32_t previous_tid;
    RunningMachine(A32Machine* machine, std::atomic<std::uint32_t>* tid)
        : previous(t_current_machine), owner_tid(tid), previous_tid(0) {
        t_current_machine = machine;
        previous_tid = owner_tid->exchange(::gettid());
        if (previous_tid != 0 && previous_tid != static_cast<std::uint32_t>(::gettid())) {
            ARMBAT_LOG_ERROR("Armbat",
                                "machine %p used by tid=%d while tid=%u runs it",
                                static_cast<void*>(machine), ::gettid(), previous_tid);
        }
    }
    ~RunningMachine() {
        owner_tid->store(previous_tid);
        t_current_machine = previous;
    }
};

// SVC #0xFFFFFF tells the host to stop; SVC #0 is the Linux syscall trap and
// every other immediate belongs to an HLE stub.
constexpr std::uint32_t kHaltSvc = 0x00FFFFFFu;

// CP15 as far as a user-mode ARMv7 program can see it. Only the thread pointer
// registers are meaningful here: TPIDRURW (c13, c0, 2) is writable and TPIDRURO
// (c13, c0, 3) is the read-only copy the kernel keeps in sync, which is what
// bionic's inlined TLS access reads.
class Cp15 final : public Dynarmic::A32::Coprocessor {
public:
    explicit Cp15(std::uint32_t* tls_base) : tls_base_(tls_base) {}

    std::optional<Callback> CompileInternalOperation(bool /*two*/, unsigned /*opc1*/,
                                                     CoprocReg /*CRd*/, CoprocReg /*CRn*/,
                                                     CoprocReg /*CRm*/,
                                                     unsigned /*opc2*/) override {
        // A data operation on cp15 has no meaning here; accept and ignore it
        // instead of raising a coprocessor exception the guest cannot handle.
        return Callback{&Cp15::Ignore, nullptr};
    }

    CallbackOrAccessOneWord CompileSendOneWord(bool /*two*/, unsigned opc1, CoprocReg CRn,
                                               CoprocReg CRm, unsigned opc2) override {
        if (opc1 == 0 && CRn == CoprocReg::C13 && CRm == CoprocReg::C0 && opc2 == 2) {
            return Callback{&Cp15::WriteThreadPointer, tls_base_};
        }
        // Writes to any other cp15 register are dropped: the guest asks for
        // features it cannot observe from inside the container.
        return &scratch_[2];
    }

    CallbackOrAccessTwoWords CompileSendTwoWords(bool /*two*/, unsigned /*opc*/,
                                                 CoprocReg /*CRm*/) override {
        return std::array<std::uint32_t*, 2>{&scratch_[2], &scratch_[3]};
    }

    CallbackOrAccessOneWord CompileGetOneWord(bool /*two*/, unsigned opc1, CoprocReg CRn,
                                              CoprocReg CRm, unsigned opc2) override {
        if (opc1 == 0 && CRn == CoprocReg::C13 && CRm == CoprocReg::C0 &&
            (opc2 == 2 || opc2 == 3)) {
            // Handing back the variable's address makes the JIT emit a direct
            // load, so a later SetTlsBase is visible to already-compiled code.
            return tls_base_;
        }
        return &scratch_[0];
    }

    CallbackOrAccessTwoWords CompileGetTwoWords(bool /*two*/, unsigned /*opc*/,
                                                CoprocReg /*CRm*/) override {
        // MRRC on cp15 reads a pair the container does not model (the counter
        // is the usual one); zeroes keep the code running.
        return std::array<std::uint32_t*, 2>{&scratch_[0], &scratch_[1]};
    }

    std::optional<Callback> CompileLoadWords(bool /*two*/, bool /*long_transfer*/,
                                             CoprocReg /*CRd*/,
                                             std::optional<std::uint8_t> /*option*/) override {
        return Callback{&Cp15::Ignore, nullptr};
    }

    std::optional<Callback> CompileStoreWords(bool /*two*/, bool /*long_transfer*/,
                                              CoprocReg /*CRd*/,
                                              std::optional<std::uint8_t> /*option*/) override {
        return Callback{&Cp15::Ignore, nullptr};
    }

private:
    static std::uint64_t WriteThreadPointer(void* user_arg, std::uint32_t value,
                                            std::uint32_t /*unused*/) {
        *static_cast<std::uint32_t*>(user_arg) = value;
        return 0;
    }

    static std::uint64_t Ignore(void*, std::uint32_t, std::uint32_t) { return 0; }

    // Reads and writes the container does not model land here. Static storage is
    // required: the JIT embeds these addresses in compiled code.
    inline static std::uint32_t scratch_[4] = {};

    std::uint32_t* tls_base_;
};

class Callbacks final : public Dynarmic::A32::UserCallbacks {
public:
    Callbacks(GuestArena& arena, std::uint64_t tick_budget)
        : arena_(arena), tick_budget_(tick_budget) {}

    void Attach(Dynarmic::A32::Jit* jit) { jit_ = jit; }

    // Dynarmic emits fastmem fallbacks after the block. The B.EQ returning
    // from the memory abort check can only reach +/-1 MiB. Leave room for
    // instructions such as STM that emit several accesses per guest tick.
    // The default GetTicksForCode counts one tick per guest instruction.
    bool PreCodeReadHook(bool /*is_thumb*/, VAddr /*pc*/, Dynarmic::A32::IREmitter& ir) override {
        constexpr std::size_t kMaxBlockInstructions = 256;
        if (ir.block.CycleCount() < kMaxBlockInstructions) {
            return true;
        }
        ir.SetTerm(Dynarmic::IR::Term::LinkBlock{ir.current_location});
        return false;
    }

    std::uint8_t MemoryRead8(VAddr addr) override { return Read<std::uint8_t>(addr); }
    std::uint16_t MemoryRead16(VAddr addr) override { return Read<std::uint16_t>(addr); }
    std::uint32_t MemoryRead32(VAddr addr) override { return Read<std::uint32_t>(addr); }
    std::uint64_t MemoryRead64(VAddr addr) override { return Read<std::uint64_t>(addr); }

    void MemoryWrite8(VAddr addr, std::uint8_t value) override { Write(addr, value); }
    void MemoryWrite16(VAddr addr, std::uint16_t value) override { Write(addr, value); }
    void MemoryWrite32(VAddr addr, std::uint32_t value) override { Write(addr, value); }
    void MemoryWrite64(VAddr addr, std::uint64_t value) override { Write(addr, value); }

    // STREX. The exclusive monitor has already checked that the reservation is
    // intact; the callback still compares the value it saw at LDREX time with
    // what memory holds now, and only then stores. Returning false tells the
    // guest the store failed, which is a normal outcome it retries -- a callback
    // that always fails turns every atomic into an infinite loop.
    bool MemoryWriteExclusive8(VAddr addr, std::uint8_t value,
                               std::uint8_t expected) override {
        return WriteExclusive(addr, value, expected);
    }
    bool MemoryWriteExclusive16(VAddr addr, std::uint16_t value,
                                std::uint16_t expected) override {
        return WriteExclusive(addr, value, expected);
    }
    bool MemoryWriteExclusive32(VAddr addr, std::uint32_t value,
                                std::uint32_t expected) override {
        return WriteExclusive(addr, value, expected);
    }
    bool MemoryWriteExclusive64(VAddr addr, std::uint64_t value,
                                std::uint64_t expected) override {
        return WriteExclusive(addr, value, expected);
    }

    /**
     * The chain that led to a fault.
     *
     * A bare pc tells almost nothing: the instruction is usually a call
     * through a pointer that was never filled in, and the only record of who
     * asked for that call is the stack. A32 code keeps a frame chain -- r11
     * points at the saved r11 with its return address directly above -- and
     * Thumb and ARM agree on that layout, so the callers can be read without
     * symbols, debug data or a shadow stack.
     *
     * Frames without a pointer (leaf functions, hand-written assembly) end the
     * walk early; the stack is then scanned for words that land inside a
     * loaded image, which are return addresses and still name the callers
     * around the fault.
     */
    void DumpGuestTrace(std::uint32_t pc, std::uint32_t lr, std::uint32_t sp,
                        std::uint32_t fp) {
        const char* hle = machine != nullptr ? machine->HleCallName() : nullptr;
        ARMBAT_LOG_ERROR("Armbat",
                            "fault thread: tid=%d hle=%s fp=0x%08x sp=0x%08x", ::gettid(),
                            hle != nullptr ? hle : "-", fp, sp);
        ARMBAT_LOG_ERROR("Armbat", "fault trace:");
        ARMBAT_LOG_ERROR("Armbat", "  #00 pc  %s",
                            armbat::DescribeGuestAddress(pc).c_str());
        ARMBAT_LOG_ERROR("Armbat", "  #01 lr  %s",
                            armbat::DescribeGuestAddress(lr).c_str());
        int slot = 2;
        std::uint32_t frame = fp;
        while (slot < kMaxFrames) {
            if ((frame & 3u) != 0 || frame < sp || !arena_.IsMapped(frame, 8)) {
                break;
            }
            std::uint32_t pair[2];
            std::memcpy(pair, arena_.Ptr(frame), sizeof(pair));
            const std::uint32_t next = pair[0];
            const std::uint32_t ret = pair[1];
            if (ret == 0) {
                break;
            }
            ARMBAT_LOG_ERROR("Armbat", "  #%02d fp  %s", slot,
                                armbat::DescribeGuestAddress(ret).c_str());
            ++slot;
            if (next <= frame) {
                break;
            }
            frame = next;
        }
        if (slot == 2) {
            DumpStackFrames(sp, slot);
        }
    }

    // Without a frame pointer the callers are still on the stack: a call leaves
    // its return address there, and the four bytes in front of it are the call
    // itself. A32Machine does that test, so what lands here is a call chain and
    // not every pointer a frame happens to hold.
    //
    // One frame per line on purpose: logcat drops whatever does not fit into a
    // single entry, and a report that loses its last frames loses the caller
    // that explains the fault.
    void DumpStackFrames(std::uint32_t sp, int first) {
        if (machine == nullptr) {
            return;
        }
        const std::vector<std::uint32_t> frames = machine->GuestReturnAddresses(sp, 0x2000);
        if (frames.empty()) {
            return;
        }
        ARMBAT_LOG_ERROR("Armbat", "fault stack: %zu return addresses",
                            frames.size());
        int slot = first;
        std::uint32_t previous = 0;
        for (std::size_t i = 0; i < frames.size() && slot < kMaxFrames; ++i) {
            if (frames[i] == previous) {
                continue;
            }
            previous = frames[i];
            ARMBAT_LOG_ERROR("Armbat", "  #%02d stk %s", slot,
                                armbat::DescribeGuestAddress(frames[i]).c_str());
            ++slot;
        }
    }

    // The platform calls this thread made just before the fault. A null callback
    // is usually an answer the framework gave to one of them, and the call trail
    // is then the only record of what was asked.
    void DumpRecentCalls() {
        const std::vector<std::string> trail =
            armbat::RecentCallsOfThread(static_cast<std::int32_t>(::gettid()), 12);
        if (trail.empty()) {
            return;
        }
        std::string line;
        for (const std::string& call : trail) {
            if (!line.empty()) {
                line += ' ';
            }
            line += call;
        }
        ARMBAT_LOG_ERROR("Armbat", "fault calls: %s", line.c_str());
    }

    // A PLT stub loads its target from a GOT cell and leaves that cell's address
    // in r12, so the cell says whether the guest had no import resolved or the
    // stub computed the wrong address.
    void DumpImportCell(std::uint32_t cell) {
        const std::string where = armbat::DescribeGuestAddress(cell);
        if (!arena_.IsMapped(cell - 8, 24)) {
            ARMBAT_LOG_ERROR("Armbat", "fault got: r12=%s unreadable",
                                where.c_str());
            return;
        }
        std::uint32_t words[6];
        std::memcpy(words, arena_.Ptr(cell - 8), sizeof(words));
        ARMBAT_LOG_ERROR("Armbat",
                            "fault got: r12=%s target=%s cells: %08x %08x [%08x] %08x %08x %08x",
                            where.c_str(), armbat::DescribeGuestAddress(words[2]).c_str(),
                            words[0], words[1], words[2], words[3], words[4], words[5]);
    }

    std::optional<std::uint32_t> MemoryReadCode(VAddr addr) override {
        if (jit_ != nullptr) {
            recent_pcs_[recent_count_ & (kRecentPcs - 1)] = addr;
            ++recent_count_;
        }
        if (!arena_.IsMapped(addr, 4)) {
            // A jump to nothing is almost always a call through a pointer the
            // guest never filled in; the frames above still hold the call chain.
            Fail("instruction fetch from unmapped guest address " + Hex(addr));
            if (jit_ != nullptr) {
                DumpImportCell(jit_->Regs()[12]);
            }
            return std::nullopt;
        }
        std::uint32_t value;
        std::memcpy(&value, arena_.Ptr(addr), sizeof(value));
        return value;
    }

    void InterpreterFallback(VAddr pc, size_t num_instructions) override {
        Fail("interpreter fallback (unimplemented instruction) at " + Hex(pc) + ", " +
             std::to_string(num_instructions) + " instruction(s)");
    }

    void CallSVC(std::uint32_t svc) override {
        // A blocking syscall on the other side of a signal is the only place a
        // parked thread comes back to life, so pending signals are delivered
        // before the call runs: the guest's own signal frame expects the
        // registers of the code that was interrupted, and here they are whole.
        if (machine != nullptr) {
            machine->RunSafePoint();
            // A patched instruction: the debugger gets the trap before anything
            // else looks at the number, because the number is the debugger's.
            if (svc == armbat::kDebugSvc && armbat::DebugHandleTrapSvc(*machine, svc)) {
                return;
            }
        }
        if (svc == kHaltSvc) {
            if (jit_ != nullptr) {
                jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
            }
            return;
        }
        if (svc_handlers != nullptr && machine != nullptr) {
            for (auto& handler : *svc_handlers) {
                if (handler && handler(svc, *machine)) {
                    // A blocking syscall is where a parked thread learns it was
                    // signalled. On a device the handler runs on the way out of
                    // the syscall and only then does the caller see EINTR, so
                    // both happen together. Deferring the handler to the next
                    // SVC splits them: libmono's suspend loop re-entered
                    // sigsuspend before its restart flag was set and slept
                    // forever, waiting for a signal that had already arrived.
                    if (machine != nullptr) {
                        machine->RunSafePoint();
                    }
                    return;
                }
            }
        }
        Fail("unhandled SVC #" + std::to_string(svc));
        if (jit_ != nullptr) {
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        }
    }

    void ExceptionRaised(VAddr pc, Dynarmic::A32::Exception exception) override {
        int signal = 0;
        int code = 0;
        switch (exception) {
        case Dynarmic::A32::Exception::UndefinedInstruction:
        case Dynarmic::A32::Exception::UnpredictableInstruction:
        case Dynarmic::A32::Exception::DecodeError:
            signal = 4;  // SIGILL
            code = 1;    // ILL_ILLOPC
            break;
        case Dynarmic::A32::Exception::Breakpoint:
            signal = 5;  // SIGTRAP
            code = 1;    // TRAP_BRKPT
            break;
        case Dynarmic::A32::Exception::NoExecuteFault:
            signal = 11;  // SIGSEGV
            code = 2;     // SEGV_ACCERR
            break;
        default:
            break;
        }
        if (signal != 0 && machine != nullptr && HasGuestSignalHandler(signal)) {
            if (jit_ != nullptr) {
                const auto& regs = jit_->Regs();
                const std::uint32_t cpsr = jit_->Cpsr();
                std::uint32_t word = 0;
                (void)machine->ReadGuestWord(pc, &word);
                const std::string where = armbat::DescribeGuestAddress(pc);
                ARMBAT_LOG_ERROR(
                    "Armbat",
                    "guest exception %d: pc=%s (0x%08x) word=%08x cpsr=%08x thumb=%d "
                    "r12=%08x lr=%08x sp=%08x",
                    static_cast<int>(exception), where.c_str(),
                    static_cast<unsigned>(pc), word, static_cast<unsigned>(cpsr),
                    (cpsr & 0x20) != 0, static_cast<unsigned>(regs[12]),
                    static_cast<unsigned>(regs[14]), static_cast<unsigned>(regs[13]));
                DumpImportCell(regs[12]);
                DumpGuestTrace(pc, regs[14], regs[13], regs[11]);
            }
            pending_sync = true;
            pending_signal = signal;
            pending_code = code;
            pending_pc = pc;
            pending_address = pc;
            if (jit_ != nullptr) {
                jit_->HaltExecution(Dynarmic::HaltReason::UserDefined4);
            }
            return;
        }
        std::uint32_t word = 0;
        if (machine != nullptr) {
            (void)machine->ReadGuestWord(pc, &word);
        }
        std::string around;
        for (std::uint32_t offset : {16u, 12u, 8u, 4u}) {
            std::uint32_t previous = 0;
            if (machine != nullptr && machine->ReadGuestWord(pc - offset, &previous)) {
                around += " " + Hex(previous);
            }
        }
        const std::string where = armbat::DescribeGuestAddress(pc);
        Fail("guest exception " + std::to_string(static_cast<int>(exception)) + " at " + where +
             " (" + Hex(pc) + ") word=" + Hex(word) + " before:" + around +
             " cpsr=" + Hex(jit_ != nullptr ? jit_->Cpsr() : 0));
        if (jit_ != nullptr) {
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        }
    }

    void AddTicks(std::uint64_t ticks) override {
        ticks_ += ticks;
        if (jit_ != nullptr) {
            recent_pcs_[recent_count_ & (kRecentPcs - 1)] = jit_->Regs()[15];
            ++recent_count_;
        }
        if (jit_ != nullptr && TakeGuestSample()) {
            ARMBAT_LOG_INFO("Armbat", "sample: pc=0x%08x lr=0x%08x sp=0x%08x",
                                jit_->Regs()[15], jit_->Regs()[14], jit_->Regs()[13]);
        }
    }

    // A guest that jumps to nothing leaves no trace of how it got there, so
    // every thread keeps the last few block addresses it ran.
    void DumpRecentBlocks() const {
        if (recent_count_ == 0) {
            return;
        }
        std::string line = "recent blocks:";
        const std::uint32_t samples = std::min<std::uint32_t>(recent_count_, kRecentPcs);
        for (std::uint32_t index = 0; index < samples; ++index) {
            const std::uint32_t slot = (recent_count_ - samples + index) & (kRecentPcs - 1);
            line += " " + armbat::DescribeGuestAddress(recent_pcs_[slot]);
        }
        ARMBAT_LOG_ERROR("Armbat", "%s", line.c_str());
    }

    std::uint64_t GetTicksRemaining() override {
        return tick_budget_ > ticks_ ? tick_budget_ - ticks_ : 0;
    }

    // Relative to now: the counter is cumulative across runs, so an absolute
    // budget would be silently useless after the first few million ticks.
    void SetTickBudget(std::uint64_t budget) { tick_budget_ = ticks_ + budget; }

    std::uint64_t RetiredTicks() const { return ticks_; }
    std::uint64_t CallbackReads() const { return reads_; }
    std::uint64_t CallbackWrites() const { return writes_; }
    void ResetTicks() { ticks_ = 0; }
    void ResetCounters() const { reads_ = 0; writes_ = 0; }
    // The fault trace keeps the last addresses the JIT fetched. A machine handed
    // to the next thread would otherwise open its trace with the previous
    // thread's code, which reads as evidence for a fault it has nothing to do
    // with. Specialised dispatch only needs the count back at zero.
    void ResetRecentPcs() { recent_count_ = 0; }

    const std::string& Error() const { return error_; }
    void ClearError() { error_.clear(); }
    void NoteError(std::string message) { Fail(std::move(message)); }

private:
    // An access the arena cannot serve is a fault, not a value. The guest's own
    // signal handler is what turns it into an exception -- Mono converts a read
    // of a near-null address into a NullReferenceException and resumes at its
    // own thrower -- so the container reports the fault and stops the run at
    // the instruction that caused it. The zero returned below never reaches the
    // guest: the halt is checked before the loaded value is used, which is what
    // makes the run stop at the faulting instruction and not at the end of the
    // block. A run that carried the zero on would die somewhere else entirely,
    // and its stack would name nothing.
    template <typename T>
    T Read(VAddr addr) {
        ++reads_;
        if (!arena_.IsMapped(addr, sizeof(T))) {
            NoteFault(addr, sizeof(T), false);
            return 0;
        }
        if (machine != nullptr) {
            armbat::DebugNoteAccess(*machine, addr, sizeof(T), false, 0);
        }
        T value;
        std::memcpy(&value, arena_.Ptr(addr), sizeof(value));
        return value;
    }

    template <typename T>
    void Write(VAddr addr, T value) {
        ++writes_;
        if (!arena_.IsWritable(addr, sizeof(T))) {
            NoteFault(addr, sizeof(T), true);
            return;
        }
        if (machine != nullptr) {
            armbat::DebugNoteAccess(*machine, addr, sizeof(T), true,
                                    static_cast<std::uint64_t>(value));
        }
        std::memcpy(arena_.Ptr(addr), &value, sizeof(value));
    }

    template <typename T>
    bool WriteExclusive(VAddr addr, T value, T expected) {
        ++writes_;
        if (!arena_.IsWritable(addr, sizeof(T))) {
            NoteFault(addr, sizeof(T), true);
            return false;
        }
        // An exclusive access the access size does not divide is an alignment
        // fault on the device, and the host cannot even attempt it: an atomic on
        // a misaligned cell compiles to LDAXR/STLXR, which raises SIGBUS for the
        // whole process instead of a fault for the one guest thread. Report the
        // fault the guest would have got; the reservation is not taken.
        if ((addr & (sizeof(T) - 1)) != 0) {
            NoteFault(addr, sizeof(T), true);
            return false;
        }
        // A compare and a store are one step: another guest thread's plain
        // store between them would be lost, and the guest would be told the
        // reservation held when it no longer did.
        T* const cell = reinterpret_cast<T*>(arena_.Ptr(addr));
        if (!__atomic_compare_exchange_n(cell, &expected, value, false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST)) {
            return false;  // the reservation was lost to another writer
        }
        return true;
    }

    static std::string Hex(std::uint32_t value) {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "0x%08x", value);
        return buffer;
    }

    void Fail(std::string message) {
        const bool first = error_.empty();
        // The JIT keeps the register file of the running block; r15 is the
        // instruction that faulted, which is the only way to tell where in
        // an initializer the container handed out a bad pointer.
        std::uint32_t pc = 0;
        std::uint32_t regs[16] = {};
        if (jit_ != nullptr) {
            for (std::size_t i = 0; i < 16; ++i) {
                regs[i] = jit_->Regs()[i];
            }
            pc = regs[15];
        }
        char suffix[288];
        std::snprintf(suffix, sizeof(suffix),
                      " (pc=0x%08x lr=0x%08x sp=0x%08x cpsr=0x%08x r0=0x%08x r1=0x%08x "
                      "r2=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x "
                      "r8=0x%08x r12=0x%08x)",
                      pc, regs[14], regs[13], jit_ != nullptr ? jit_->Cpsr() : 0, regs[0],
                      regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7], regs[8],
                      regs[12]);
        std::string text = std::move(message) + suffix;
        if (first) {
            error_ = text;
        }
        // Every error is printed, not only the first: an "unhandled SVC" that
        // ends a run after an earlier fault used to be dropped here, and the
        // line that explains the run was the one that never appeared.
        ARMBAT_LOG_ERROR("Armbat", "%s", text.c_str());

        if (first && jit_ != nullptr) {
            // Every fault gets the same report. A read of address zero used to
            // arrive with less than a jump to zero: the stack scan and the
            // blocks, but not the frame chain and not the calls that led here,
            // which are exactly what names the caller of the bad pointer.
            DumpGuestTrace(pc, regs[14], regs[13], regs[11]);
            DumpRecentBlocks();
            DumpRecentCalls();
        }
        // A fault has to stop the block. Running it again would re-execute
        // the same bad access forever: a load from an unmapped page returns
        // a value, and a store that cannot complete turns an atomic loop
        // into a spin that never reports anything.
        //
        // Only while a block is running. The memory-abort path reports after
        // Run() has returned, and a halt flag set there is not a stop of the
        // current run but of the next one, at its first block boundary.
        if (jit_ != nullptr && jit_->IsExecuting()) {
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined1);
        }
        // The report is the reason this run is being read at all, and the
        // process may die before the writer thread drains its queue.
        armbat::LogFlush();
    }

    void NoteFault(VAddr addr, std::uint32_t size, bool write) {
        if (machine != nullptr) {
            machine->NoteMemoryFault(addr, size, write);
        }
        if (jit_ != nullptr) {
            // MemoryAbort is the only halt dynarmic reports from inside a
            // block, and the emitted check returns with r15 on the faulting
            // instruction, which is the pc the guest handler has to see.
            jit_->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        }
    }

    GuestArena& arena_;
    std::uint64_t tick_budget_;
    std::uint64_t ticks_ = 0;
    static constexpr std::uint32_t kRecentPcs = 8;
    // A report is read by a person and by tools/debug_log.py, not replayed: a
    // deep chain of static constructors says nothing past the first frames.
    static constexpr int kMaxFrames = 24;
    std::uint32_t recent_pcs_[kRecentPcs] = {};
    std::uint32_t recent_count_ = 0;
    mutable std::uint64_t reads_ = 0;
    mutable std::uint64_t writes_ = 0;
    Dynarmic::A32::Jit* jit_ = nullptr;
    std::string error_;

public:
    // Set by Impl; tried in order for SVC #n. First true wins.
    std::vector<A32Machine::SvcHandler>* svc_handlers = nullptr;
    A32Machine* machine = nullptr;
    // A synchronous CPU exception caught with a guest handler installed is
    // handed to RunJit, which starts the handler in the outer JIT context.
    bool pending_sync = false;
    int pending_signal = 0;
    int pending_code = 0;
    VAddr pending_pc = 0;
    VAddr pending_address = 0;
};

}  // namespace

namespace {

// Code memory is shared, translation caches are not: a machine keeps its own
// Jit, and dynarmic drops only the blocks of the Jit that was flushed. A guest
// that rewrites instructions at run time -- Mono emits and patches ARM callsites
// and flushes them immediately -- expects the new instructions to be what every
// thread runs next. Reaching only the flushing thread left the others running
// translations of code that no longer existed, and which thread held the stale
// block decided whether the guest worked at all.
//
// A flush from another thread walks the Jit list of every machine, and Mono
// asks for one after every compiled C# method. Holding the registry lock for the
// whole walk made every thread that rewrote code stop every other thread, so a
// flush snapshots the registry and does the work outside the lock.
//
// The snapshot cannot hold raw pointers: a machine may be destroyed while the
// snapshot is being walked. Each machine is registered through a link that owns
// the lock both sides take -- the flush holds it while it walks the machine, the
// destructor holds it to mark the machine gone.
struct MachineLink {
    // Named for the profiler: this is the lock every guest thread and every
    // platform callback takes to find its own machine, so if anything serialises
    // startup, the wait and the holder show up here.
    ARMBAT_LOCKABLE(std::mutex, mutex);
    A32Machine* machine = nullptr;
};

ARMBAT_LOCKABLE(std::mutex, g_machines_mutex);
std::vector<std::shared_ptr<MachineLink>> g_machines;

}  // namespace

struct A32Machine::Impl {
    // dynarmic drops its whole translation cache when less than a megabyte is
    // left, and re-translates everything the guest touches afterwards. A game
    // with tens of megabytes of armv7 code compiles into a cache this size many
    // times over, so a small cache turns into a permanent recompile loop: the
    // frame rate falls, the world takes longer to load, and the CPU is busy
    // translating code it had already translated a second earlier. This is the
    // largest cache dynarmic supports, and the pages behind it are only
    // committed as translation reaches them.
    static constexpr std::size_t kMainCodeCache = 128 * 1024 * 1024;
    static constexpr std::size_t kNestedCodeCache = 16 * 1024 * 1024;

    Impl(GuestArena& arena, const Config& settings)
        : arena(arena), config(settings) {
        if (config.exclusive_monitor == nullptr) {
            config.exclusive_monitor =
                std::make_shared<Dynarmic::ExclusiveMonitor>(Config::kProcessorLimit);
        }
        // Nesting deeper than this is a bug, not a call shape: every level needs
        // its own Jit and its own 16 MiB code cache.
        stack.reserve(kMaxDepth);
        jits.reserve(kMaxDepth);
        callback_set.reserve(kMaxDepth);
        stack.push_back(AddJit(kMainCodeCache));
        // jits.front() is never replaced, so another thread may halt it without
        // walking the vector that nested calls grow.
        base_jit = jits.front().get();
        active_jit.store(base_jit, std::memory_order_release);
        active_depth.store(1, std::memory_order_release);
    }

    static constexpr std::size_t kMaxDepth = 32;
    // The same value guest_container passes as "no budget".
    static constexpr std::uint64_t kNoBudget = 1ull << 60;

    // The Jit that owns this thread's register file, and how deep the nesting is.
    // Written by the owning thread whenever `stack` changes, read by the threads
    // that halt this machine (Stop, RequestSignal, the watchdog sample). `stack`
    // itself must never be read from another thread: nested calls grow it, and a
    // grown vector frees the buffer a reader would be looking at. The Jit objects
    // live in `jits` and are never destroyed before the machine, so a pointer
    // read here stays valid.
    std::atomic<Dynarmic::A32::Jit*> active_jit{nullptr};
    std::atomic<std::size_t> active_depth{0};

    void PushJit(Dynarmic::A32::Jit* jit) {
        stack.push_back(jit);
        active_depth.store(stack.size(), std::memory_order_release);
        active_jit.store(jit, std::memory_order_release);
    }

    void PopJit() {
        stack.pop_back();
        active_depth.store(stack.size(), std::memory_order_release);
        active_jit.store(stack.empty() ? base_jit : stack.back(), std::memory_order_release);
    }

    // A Jit cannot be re-entered (dynarmic asserts on it), so a guest call made
    // from inside an SVC handler runs on its own Jit with its own register file.
    // The stack mirrors the nesting depth; nothing is copied between them except
    // the result and the thread-local state, which lives outside the register
    // file anyway.
    Dynarmic::A32::Jit* AddJit(std::size_t code_cache_size) {
        auto callbacks = std::make_unique<Callbacks>(arena, tick_budget.load(std::memory_order_relaxed));

        Dynarmic::A32::UserConfig user_config{};
        user_config.callbacks = callbacks.get();
        user_config.global_monitor = config.exclusive_monitor.get();
        user_config.processor_id = config.processor_id;
        user_config.arch_version = Dynarmic::A32::ArchVersion::v7;
        user_config.enable_cycle_counting = config.cycle_counting;
        user_config.always_little_endian = true;
        user_config.code_cache_size = code_cache_size;
        // A memory access the arena cannot serve has to end the block where it
        // happened. Without the emitted check the block runs to its terminal
        // with an invented zero, and the fault lands in the guest's lap at the
        // end of the block: an address it cannot explain and a pc that is not
        // the one that faulted. The check costs three host instructions on the
        // path that already made a host call, and only there.
        user_config.check_halt_on_memory_access = true;
        if (config.fastmem && arena.Ok() && !armbat::DebugSlowMemory()) {
            user_config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(arena.Base());
        }
        if (!config.block_linking) {
            user_config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        // cp15 must be installed before the Jit is built: the coprocessor table is
        // read when blocks are compiled, and `mrc p15` appears in ordinary code.
        user_config.coprocessors[15] = std::make_shared<Cp15>(&tls_base);
        auto jit = std::make_unique<Dynarmic::A32::Jit>(user_config);
        jit->SetCpsr(kUserModeCpsr);
        callbacks->Attach(jit.get());
        callbacks->svc_handlers = &svc_handlers;
        callbacks->machine = owner;
        callback_set.push_back(std::move(callbacks));
        // A flush on another thread walks this list, so it grows under the same
        // per-machine lock that a flush holds. A Jit added after a flush cannot
        // be stale: its cache is empty.
        const std::lock_guard lock(jits_mutex);
        jits.push_back(std::move(jit));
        return jits.back().get();
    }

    // A range the guest rewrote: every Jit of this machine has to drop its
    // translations of it before any thread runs them again. Dynarmic only queues
    // the range and raises HaltReason::CacheInvalidation; a machine that is not
    // executing consumes the queue on its next Run, before it retires anything,
    // so a sleeping or pooled machine needs no extra bookkeeping here.
    void InvalidateJitRanges(std::uint32_t address, std::size_t length) {
        const std::lock_guard lock(jits_mutex);
        for (auto& jit : jits) {
            jit->InvalidateCacheRange(address, length);
        }
    }

    void ClearJitCaches() {
        const std::lock_guard lock(jits_mutex);
        for (auto& jit : jits) {
            jit->ClearCache();
        }
    }

    Dynarmic::A32::Jit& Current() { return *stack.back(); }

    // Runs guest code at `entry` with the given AAPCS arguments. `lr` is the
    // address the callee returns to: either the SVC sentinel (blob routines that
    // end with SVC themselves) or the return trap (real library functions).
    std::uint32_t Invoke(Dynarmic::A32::Jit& target, std::uint32_t lr, std::uint32_t entry,
                         const std::vector<std::uint32_t>& args,
                         std::uint32_t stack_pointer) {
        if (target.IsExecuting()) {
            ARMBAT_LOG_ERROR("Armbat",
                                "run: jit already executing jit=%p tid=%d owner=%u depth=%zu "
                                "front=%p",
                                static_cast<void*>(&target), ::gettid(), running_tid.load(),
                                stack.size(), static_cast<void*>(stack.front()));
        }
        RunningMachine running(owner, &running_tid);
        auto& regs = target.Regs();
        regs.fill(0);
        fault.pending = false;

        // AAPCS puts arguments five and up in the caller's argument area, which
        // lies at the callee's SP -- the caller allocates it below its own SP.
        // Writing them above the SP we were given put them into the frame of
        // whatever called the container, and on a fresh thread stack the top few
        // words are not even mapped, so the arguments were dropped in silence.
        std::uint32_t callee_sp = stack_pointer;
        const std::size_t stacked = args.size() > 4 ? args.size() - 4 : 0;
        if (stacked != 0) {
            callee_sp = (stack_pointer - static_cast<std::uint32_t>(4 * stacked)) & ~7u;
        }
        regs[13] = callee_sp;

        std::size_t index = 0;
        for (std::uint32_t arg : args) {
            if (index < 4) {
                regs[index] = arg;
            } else {
                const std::uint32_t slot =
                    callee_sp + static_cast<std::uint32_t>(4 * (index - 4));
                if (arena.IsMapped(slot, 4)) {
                    std::memcpy(arena.Ptr(slot), &arg, sizeof(arg));
                } else {
                    // Silent here means a callee reading a garbage argument,
                    // which is several hours of looking at the wrong function.
                    ARMBAT_LOG_ERROR("Armbat",
                                     "run: argument %zu at 0x%08x is not mapped "
                                     "(entry=0x%08x sp=0x%08x args=%zu)",
                                     index, slot, entry, stack_pointer, args.size());
                }
            }
            ++index;
        }
        // A function pointer with bit 0 set means Thumb: the JIT selects the
        // decoder from CPSR.T, not from the address, so both have to be set up.
        const bool thumb = (entry & 1u) != 0;
        regs[14] = lr;
        regs[15] = entry & ~1u;
        target.SetCpsr(kUserModeCpsr | (thumb ? kThumbBit : 0u));
        return RunJit(target);
    }

    // A run is sliced. dynarmic re-reads the halt flag -- and therefore the
    // watchdog's stop request -- only where a block hands control back to it,
    // and a guest loop of linked blocks never does. A finite tick budget forces
    // that hand-back once per slice, which costs one return per few tens of
    // milliseconds of guest time and keeps Stop(), hang samples and cache
    // flushes as responsive as they were without linking.
    static constexpr std::uint64_t kSliceTicks = 20'000'000;
    // While a hardware watch holds a page away from the guest, the fault it raises
    // has to be turned into an event and the page protected again, and the only
    // place that can happen is a return from Run(). A short slice makes that
    // happen close enough to the access for the record to be useful.
    static constexpr std::uint64_t kHwSliceTicks = 200'000;

    // The first access of a run that the arena could not serve.
    struct Fault {
        std::uint32_t address = 0;
        std::uint32_t size = 0;
        bool write = false;
        bool pending = false;
    };

    static std::string DescribeFault(const Fault& failed) {
        char address[16];
        std::snprintf(address, sizeof(address), "0x%08x", failed.address);
        return std::string(failed.write ? "write of " : "read of ") +
               std::to_string(failed.size) + (failed.write ? " bytes to " : " bytes from ") +
               "unmapped guest address " + address;
    }

    // The callback set that owns `target`. A report has to come from the Jit
    // whose register file it describes: after a nested run the base one holds
    // r0 of the outer frame, not the pc that faulted.
    Callbacks* CallbacksOf(Dynarmic::A32::Jit& target) {
        for (std::size_t index = 0; index < jits.size(); ++index) {
            if (jits[index].get() == &target) {
                return callback_set[index].get();
            }
        }
        return callback_set.front().get();
    }

    // The JIT's run loop: CacheInvalidation is a normal exit path, not a failure.
    std::uint32_t RunJit(Dynarmic::A32::Jit& target) {
        RunningMachine running(owner, &running_tid);
        // A thread that shows up in the profiler as "guest-1234" instead of a
        // number is the difference between a timeline one can read and one that
        // needs the log next to it. Once per thread, off the hot path.
        {
            static thread_local bool named = false;
            if (!named) {
                named = true;
                char label[32];
                std::snprintf(label, sizeof(label), "guest-%d", static_cast<int>(::gettid()));
                ARMBAT_THREAD_NAME(label);
            }
        }
        // On the platform timeline this is the thread executing guest code: a gap
        // between two runs, or a run that never ends, is visible next to
        // sched_switch without any logging on the hot path.
        ARMBAT_ZONE("guest.run");
        Callbacks* const source = CallbacksOf(target);
        // SetTickBudget caps what this run may retire. It is measured in this
        // Jit's own ticks, and it has to be applied here: a slice budget set once
        // per iteration used to overwrite it, which left every caller of
        // SetTickBudget with a limit that never took effect.
        const std::uint64_t budget = tick_budget.load(std::memory_order_relaxed);
        const std::uint64_t started = source->RetiredTicks();
        // A run that keeps faulting without making progress is a handler that
        // resumes somewhere that faults again; the report is worth more than
        // the answer it would eventually give.
        int delivered = 0;
        for (;;) {
            // The debugger's stop. A thread that arrives here is between blocks,
            // with a complete register file and no guest lock held, which is the
            // only place another thread may look at it without corrupting it.
            armbat::DebugRearmWatches();
            if (owner != nullptr && armbat::DebugShouldPark(*owner)) {
                armbat::DebugPark(*owner);
            }
            std::uint64_t slice = armbat::DebugHardwareWatchesArmed() ? kHwSliceTicks
                                                                     : kSliceTicks;
            if (budget != kNoBudget) {
                const std::uint64_t used = source->RetiredTicks() - started;
                if (used >= budget) {
                    halt_reason = HaltReason{};
                    source->NoteError("run stopped after " + std::to_string(budget) +
                                      " guest ticks (tick budget)");
                    break;
                }
                slice = std::min(slice, budget - used);
            }
            for (auto& callbacks : callback_set) {
                callbacks->SetTickBudget(slice);
            }
            halt_reason = target.Run();
            if ((static_cast<std::uint32_t>(halt_reason) &
                 static_cast<std::uint32_t>(HaltReason::UserDefined4)) != 0) {
                target.ClearHalt(HaltReason::UserDefined4);
                if (owner != nullptr && source->pending_sync) {
                    const int signal = source->pending_signal;
                    const int code = source->pending_code;
                    const std::uint32_t pc = source->pending_pc;
                    const std::uint32_t address = source->pending_address;
                    source->pending_sync = false;
                    if (DeliverGuestSynchronousSignal(*owner, signal, code, pc, address)) {
                        continue;
                    }
                }
                source->pending_sync = false;
                source->NoteError("guest synchronous signal could not be delivered");
                break;
            }
            if ((static_cast<std::uint32_t>(halt_reason) &
                 static_cast<std::uint32_t>(HaltReason::MemoryAbort)) != 0) {
                // A guest access the arena could not serve. On the device the
                // access raises SIGSEGV and the guest's own handler decides
                // what happens: Mono turns a near-null read into a
                // NullReferenceException and rewrites the context so the
                // thread resumes at its thrower. Only when there is no handler,
                // or the handler leaves the context alone, is the fault fatal
                // to the run -- which is what a device does as well.
                //
                // The run stopped on the faulting instruction and not at the
                // end of its block, so the context the handler is given is the
                // one the guest would have seen.
                if (owner != nullptr && fault.pending && delivered < 4096 &&
                    DeliverGuestFault(*owner, fault.address)) {
                    fault.pending = false;
                    ++delivered;
                    continue;
                }
                const Fault failed = fault;
                fault.pending = false;
                // Report through the callbacks of the Jit that faulted: the pc
                // and the register file in the report are that run's.
                source->NoteError(DescribeFault(failed));
                break;
            }
            if ((static_cast<std::uint32_t>(halt_reason) &
                 static_cast<std::uint32_t>(HaltReason::UserDefined2)) != 0) {
                // Another thread asked this machine to stop so it could run a
                // signal handler here. That is a safe point, not the end of the
                // run: deliver and continue with the same register file.
                target.ClearHalt(HaltReason::UserDefined2);
                if (owner != nullptr) {
                    owner->RunSafePoint();
                }
                continue;
            }
            if ((static_cast<std::uint32_t>(halt_reason) &
                 static_cast<std::uint32_t>(HaltReason::UserDefined5)) != 0) {
                // The debugger asked this machine to come to a boundary. Clearing
                // the bit here and letting the loop top park is what keeps a stop
                // from being mistaken for the end of the run.
                target.ClearHalt(HaltReason::UserDefined5);
                continue;
            }
            if ((static_cast<std::uint32_t>(halt_reason) &
                 static_cast<std::uint32_t>(HaltReason::UserDefined3)) != 0) {
                // A breakpoint or tracepoint ended the block with the original
                // instruction restored and pc rewound. That instruction has to
                // run exactly once before the patch goes back on, and it cannot
                // run inside the callback that asked for it.
                std::uint32_t step_address = 0;
                if (armbat::DebugTakeStepOver(&step_address)) {
                    target.ClearHalt(HaltReason::UserDefined3);
                    halt_reason = target.Step();
                    target.ClearHalt(HaltReason::Step);
                    armbat::DebugFinishStepOver(step_address);
                    if ((static_cast<std::uint32_t>(halt_reason) &
                         static_cast<std::uint32_t>(HaltReason::MemoryAbort)) != 0) {
                        source->NoteError("the instruction stepped over by the debugger "
                                          "faulted");
                        break;
                    }
                    continue;
                }
                // Stop(). The bit is left set on purpose: a stop that arrived
                // while the machine was idle has to end the next run before it
                // retires anything, and one that arrived during this run means
                // the machine is finished, not merely between slices.
                break;
            }
            if (halt_reason == HaltReason::CacheInvalidation) {
                target.ClearHalt(HaltReason::CacheInvalidation);
                continue;
            }
            if (static_cast<std::uint32_t>(halt_reason) != 0) {
                break;
            }
            // The slice ran out with nothing to report: the guest simply has
            // more work, so it gets another slice.
        }
        return target.Regs()[0];
    }

    GuestArena& arena;
    Config config;
    A32Machine* owner = nullptr;
    // The base JIT, for halting this machine from another thread.
    Dynarmic::A32::Jit* base_jit = nullptr;
    // Signals queued by other threads, and one bit per signal number among them.
    std::mutex signals_mutex;
    std::vector<GuestSignalInfo> queued_signals;
    std::atomic<std::uint64_t> pending_signals{0};
    // Number of guest handlers currently on the stack on this machine. Kept
    // separate from the pending bits because a handler takes its bit before it
    // runs; a borrower must not enter a context whose handler is still active.
    std::atomic<unsigned> signal_deliveries{0};
    // Signals this thread currently blocks, one bit per signal number. Written
    // only by the owning thread (sigprocmask, sigsuspend, the delivery path) and
    // read by RequestSignal's target from the same thread, so it can be a plain
    // atomic: a blocked signal is still queued, it is just not deliverable yet.
    std::atomic<std::uint64_t> blocked_signals{0};
    // Bumped by RequestSignal and waited on by rt_sigsuspend, so a thread that
    // suspends on a signal is resumed by the sender rather than by a timeout.
    std::atomic<std::uint32_t> signal_ticket{0};
    A32Machine::SafePointHandler safe_point_handler;
    // Thread currently running this machine, so a machine that is busy can be
    // attributed instead of guessed at.
    std::atomic<std::uint32_t> running_tid{0};
    std::atomic<const char*> hle_call{nullptr};
    // Coarse monotonic nanoseconds when the call named by hle_call started. A
    // thread stuck in a platform call and a thread stuck in guest code look the
    // same from the watchdog unless the dump says which call and for how long,
    // and that is the one question every startup hang asks first.
    std::atomic<std::uint64_t> hle_call_start{0};
    // Platform calls nest (HLE -> Java -> native -> HLE), and the call that
    // never returns is the outer one. The inner exit used to clear the name and
    // left the watchdog with `hle=-` on exactly the thread it was meant to
    // name, so keep the enclosing frames and republish the innermost on pop.
    // Only the running thread touches the stack; the atomics above are the
    // copy the watchdog reads.
    struct HleFrame {
        const char* name;
        std::uint64_t start;
    };
    static constexpr unsigned kHleFrames = 8;
    HleFrame hle_frames[kHleFrames]{};
    unsigned hle_depth = 0;
    std::atomic<std::uint32_t> last_syscall{0};
    std::atomic<std::uint64_t> syscall_count{0};
    std::atomic<std::uint64_t> tick_budget{kNoBudget};
    std::uint32_t sp = 0;
    std::uint32_t tls_base = 0;
    std::uint32_t return_trap = 0;
    Fault fault;
    std::vector<A32Machine::SvcHandler> svc_handlers;
    std::vector<std::unique_ptr<Callbacks>> callback_set;
    // Serialises growing `jits` against a flush that walks it. Named for the
    // profiler: a flush or a nested-Jit construction that stalls shows its wait.
    ARMBAT_LOCKABLE(std::mutex, jits_mutex);
    std::vector<std::unique_ptr<Dynarmic::A32::Jit>> jits;
    // Registry handle; the destructor clears `machine` under `link->mutex`.
    std::shared_ptr<MachineLink> link;
    std::vector<Dynarmic::A32::Jit*> stack;
    HaltReason halt_reason{};
    bool nested_handler_failed = false;
};

A32Machine::A32Machine(GuestArena& arena) : A32Machine(arena, Config{}) {}

A32Machine::A32Machine(GuestArena& arena, Config config)
    : impl_(std::make_unique<Impl>(arena, config)) {
    impl_->owner = this;
    for (auto& callbacks : impl_->callback_set) {
        callbacks->machine = this;
    }
    auto link = std::make_shared<MachineLink>();
    link->machine = this;
    impl_->link = link;
    const std::lock_guard lock(g_machines_mutex);
    g_machines.push_back(std::move(link));
}

A32Machine::~A32Machine() {
    // The link outlives the machine in a snapshot another thread may be holding,
    // so the machine is detached under the link's own lock: a flush that already
    // took the link waits here until it is done, and one that took it afterwards
    // sees `machine == nullptr`.
    const std::shared_ptr<MachineLink> link = impl_->link;
    if (link != nullptr) {
        const std::lock_guard held(link->mutex);
        link->machine = nullptr;
        const std::lock_guard lock(g_machines_mutex);
        g_machines.erase(std::remove(g_machines.begin(), g_machines.end(), link),
                         g_machines.end());
    }
}

bool A32Machine::LoadCode(std::uint32_t addr, const void* data, std::size_t len) {
    if (!impl_->arena.IsWritable(addr, len)) {
        return false;
    }
    std::memcpy(impl_->arena.Ptr(addr), data, len);
    InvalidateCacheRange(addr, len);
    return true;
}

void A32Machine::SetSp(std::uint32_t sp) {
    impl_->sp = sp;
    impl_->stack.front()->Regs()[13] = sp;
}

std::uint32_t A32Machine::Sp() const { return impl_->sp; }

std::uint32_t A32Machine::Call(std::uint32_t entry, std::initializer_list<std::uint32_t> args) {
    return impl_->Invoke(*impl_->stack.front(), kSentinelLr, entry,
                         std::vector<std::uint32_t>(args), impl_->sp);
}

void A32Machine::SetReturnTrap(std::uint32_t addr) {
    impl_->return_trap = addr;
}

void A32Machine::Stop() {
    // The Jit that is running now, not stack.back(): this is called from another
    // thread during teardown, and nested calls grow `stack` on the owning thread.
    if (Dynarmic::A32::Jit* const running = impl_->active_jit.load(std::memory_order_acquire)) {
        running->HaltExecution(HaltReason::UserDefined3);
    }
}

void A32Machine::RequestDebugStop() {
    // Both the running Jit and the base one: a nested run returns to the outer
    // one, and a stop that only reached the inner would be dropped on the way
    // out. HaltExecution only sets an atomic flag, so this is safe to call from
    // any thread, including while the machine is inside a callback.
    if (Dynarmic::A32::Jit* const running = impl_->active_jit.load(std::memory_order_acquire)) {
        running->HaltExecution(HaltReason::UserDefined5);
    }
    impl_->base_jit->HaltExecution(HaltReason::UserDefined5);
}

void A32Machine::StepInstruction() {
    Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire);
    if (jit == nullptr || jit->IsExecuting()) {
        return;
    }
    jit->Step();
    // Only the step bit is ours to clear: a fault, a signal or a cache flush
    // raised by the instruction itself has to stay for the run loop to see.
    jit->ClearHalt(HaltReason::Step);
}

void A32Machine::AddSvcHandler(SvcHandler handler) {
    impl_->svc_handlers.push_back(std::move(handler));
}

void A32Machine::CopySvcHandlersFrom(const A32Machine& other) {
    impl_->svc_handlers = other.impl_->svc_handlers;
}

std::uint32_t A32Machine::CallFunction(std::uint32_t entry,
                                      const std::vector<std::uint32_t>& args) {
    if (impl_->return_trap == 0) {
        impl_->callback_set.front()->NoteError("return trap is not configured");
        return 0;
    }
    return impl_->Invoke(*impl_->stack.front(), impl_->return_trap, entry, args, impl_->sp);
}

std::uint32_t A32Machine::CallFunction(std::uint32_t entry,
                                      std::initializer_list<std::uint32_t> args) {
    return CallFunction(entry, std::vector<std::uint32_t>(args));
}

std::uint32_t A32Machine::CallNested(std::uint32_t entry,
                                     std::initializer_list<std::uint32_t> args) {
    return CallNested(entry, std::vector<std::uint32_t>(args));
}

bool A32Machine::Executing() const {
    return t_current_machine == this && Busy();
}

bool A32Machine::Busy() const {
    // base_jit, not stack: this is asked from other threads, and `stack` is
    // grown by nested calls on the owning thread. The base Jit is still running
    // while a nested one is: a nested run happens inside a callback of a base
    // run, so the base is suspended in its own Run(), not finished.
    return impl_->base_jit != nullptr && impl_->base_jit->IsExecuting();
}

std::uint32_t A32Machine::BusyThread() const {
    return impl_->running_tid.load();
}

std::uint32_t A32Machine::ProcessorId() const {
    return impl_->config.processor_id;
}

// Coarse monotonic nanoseconds for the host-call timer. It only feeds hang
// diagnostics (watchdog reports calls older than a second, "slow" marks three
// seconds), so millisecond accuracy is plenty and a coarse vDSO read is much
// cheaper than CLOCK_MONOTONIC on every platform import.
static std::uint64_t HostCallStart() {
    timespec now{};
#ifdef CLOCK_MONOTONIC_COARSE
    clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
#else
    clock_gettime(CLOCK_MONOTONIC, &now);
#endif
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000ull +
           static_cast<std::uint64_t>(now.tv_nsec);
}

void A32Machine::SetHleCall(const char* name) {
    if (name != nullptr) {
        // A wider nesting than the frame array keeps the innermost calls: those
        // are the ones a hang is reported from, and losing the older frames
        // costs only the outermost name.
        if (impl_->hle_depth == Impl::kHleFrames) {
            impl_->hle_depth = Impl::kHleFrames - 1;
        }
        impl_->hle_frames[impl_->hle_depth] = {name, HostCallStart()};
        ++impl_->hle_depth;
    } else if (impl_->hle_depth > 0) {
        --impl_->hle_depth;
    }
    const char* frame_name = nullptr;
    std::uint64_t frame_start = 0;
    if (impl_->hle_depth > 0) {
        const Impl::HleFrame& frame = impl_->hle_frames[impl_->hle_depth - 1];
        frame_name = frame.name;
        frame_start = frame.start;
    }
    // The start time is written before the name, so a reader that sees a name
    // never sees the start of the previous call: a lost race costs one wrong
    // duration, never a wrong name.
    if (frame_name != nullptr) {
        impl_->hle_call_start.store(frame_start, std::memory_order_relaxed);
        impl_->hle_call.store(frame_name, std::memory_order_release);
        return;
    }
    impl_->hle_call.store(nullptr, std::memory_order_release);
    impl_->hle_call_start.store(0, std::memory_order_relaxed);
}

const char* A32Machine::HleCallName() const { return impl_->hle_call.load(); }

std::uint64_t A32Machine::HleCallMillis() const {
    if (impl_->hle_call.load(std::memory_order_acquire) == nullptr) {
        return 0;
    }
    const std::uint64_t start = impl_->hle_call_start.load(std::memory_order_relaxed);
    if (start == 0) {
        return 0;
    }
    return (HostCallStart() - start) / 1000000ull;
}

void A32Machine::NoteMemoryFault(std::uint32_t address, std::uint32_t size, bool write) {
    if (impl_->fault.pending) {
        return;  // the first fault of a run is the one that explains it
    }
    impl_->fault.address = address;
    impl_->fault.size = size;
    impl_->fault.write = write;
    impl_->fault.pending = true;
}

bool A32Machine::HasMemoryFault() const { return impl_->fault.pending; }

std::uint32_t A32Machine::MemoryFaultAddress() const { return impl_->fault.address; }

void A32Machine::ClearMemoryFault() { impl_->fault.pending = false; }

std::uint32_t A32Machine::Cpsr() const {
    Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire);
    return jit != nullptr ? jit->Cpsr() : kUserModeCpsr;
}

void A32Machine::SetCpsr(std::uint32_t value) {
    // The running Jit, which is the one whose register file a signal context
    // describes; `stack.back()` is the same thing unless another thread is
    // looking, and then it is the vector, not the state, that gets read.
    if (Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire)) {
        jit->SetCpsr(value);
    }
}

A32Machine* CurrentGuestMachine() { return t_current_machine; }

std::uint32_t A32Machine::CallNested(std::uint32_t entry,
                                     const std::vector<std::uint32_t>& args) {
    if (impl_->return_trap == 0) {
        impl_->callback_set.front()->NoteError("return trap is not configured");
        return 0;
    }
    // The outer run is suspended on the host stack, so the nested call needs its
    // own Jit: dynarmic refuses to re-enter one.
    const std::size_t depth = impl_->stack.size();
    if (depth >= Impl::kMaxDepth) {
        impl_->callback_set.front()->NoteError(
            "nested guest call deeper than " + std::to_string(Impl::kMaxDepth) + " levels");
        return 0;
    }
    if (impl_->jits.size() <= depth) {
        impl_->AddJit(Impl::kNestedCodeCache);
    }
    Dynarmic::A32::Jit& outer = impl_->Current();
    Dynarmic::A32::Jit& nested = *impl_->jits[depth];

    // Start below the outer frame: the stack grows down, so reusing the base
    // pointer would overwrite the caller's locals.
    const std::uint32_t nested_sp = (outer.Regs()[13] - 64u) & ~7u;
    impl_->PushJit(&nested);
    const std::uint32_t result = impl_->Invoke(nested, impl_->return_trap, entry, args, nested_sp);
    impl_->PopJit();

    // A stop asked of the machine while the nested run was going has to end the
    // outer run as well: Stop() names the machine, not one Jit. The bit is taken
    // out of the nested Jit because that Jit is reused, and left in place it
    // would end the next nested call before it ran anything.
    if ((static_cast<std::uint32_t>(impl_->halt_reason) &
         static_cast<std::uint32_t>(HaltReason::UserDefined3)) != 0) {
        nested.ClearHalt(HaltReason::UserDefined3);
        outer.HaltExecution(HaltReason::UserDefined3);
    }
    nested.ClearHalt(HaltReason::UserDefined1);
    nested.ClearHalt(HaltReason::CacheInvalidation);
    outer.Regs()[0] = result;
    outer.Regs()[1] = nested.Regs()[1];  // 64-bit results live in r0:r1
    return result;
}

bool A32Machine::Thumb() const {
    return (Cpsr() & kThumbBit) != 0;
}

std::uint32_t A32Machine::CallNestedPreservingRegisters(
    std::uint32_t entry, const std::vector<std::uint32_t>& args) {
    impl_->nested_handler_failed = false;
    if (impl_->return_trap == 0) {
        impl_->callback_set.front()->NoteError("return trap is not configured");
        return 0;
    }
    const std::size_t depth = impl_->stack.size();
    if (depth >= Impl::kMaxDepth) {
        impl_->callback_set.front()->NoteError(
            "nested guest call deeper than " + std::to_string(Impl::kMaxDepth) + " levels");
        return 0;
    }
    if (impl_->jits.size() <= depth) {
        impl_->AddJit(Impl::kNestedCodeCache);
    }
    Dynarmic::A32::Jit& outer = impl_->Current();
    Dynarmic::A32::Jit& nested = *impl_->jits[depth];
    // The handler runs on the interrupted thread's own stack, so its frames sit
    // where the guest's stack scan expects them.
    const std::array<std::uint32_t, 16> saved_regs = outer.Regs();
    const std::uint32_t saved_cpsr = outer.Cpsr();

    Callbacks* const nested_callbacks = impl_->CallbacksOf(nested);
    const bool had_error = !nested_callbacks->Error().empty();

    const std::uint32_t nested_sp = (saved_regs[13] - 64u) & ~7u;
    impl_->PushJit(&nested);
    const std::uint32_t result =
        impl_->Invoke(nested, impl_->return_trap, entry, args, nested_sp);
    impl_->PopJit();
    impl_->nested_handler_failed = !had_error && !nested_callbacks->Error().empty();

    if ((static_cast<std::uint32_t>(impl_->halt_reason) &
         static_cast<std::uint32_t>(HaltReason::UserDefined3)) != 0) {
        nested.ClearHalt(HaltReason::UserDefined3);
        outer.HaltExecution(HaltReason::UserDefined3);
    }
    nested.ClearHalt(HaltReason::UserDefined1);
    nested.ClearHalt(HaltReason::UserDefined2);
    nested.ClearHalt(HaltReason::CacheInvalidation);
    // Unlike CallNested, nothing is carried back: a signal handler returns to
    // the instruction stream it interrupted, and that stream keeps its r0/r1.
    outer.Regs() = saved_regs;
    outer.SetCpsr(saved_cpsr);
    return result;
}

bool A32Machine::NestedHandlerFailed() const {
    return impl_->nested_handler_failed;
}

void A32Machine::RequestSignal(const GuestSignalInfo& signal) {
    if (signal.signal == 0 || signal.signal > 64) {
        return;
    }
    {
        const std::lock_guard lock(impl_->signals_mutex);
        auto& queued = impl_->queued_signals;
        // As the kernel queues them: a timer has one entry, which counts the
        // expirations; of the other signals only the real-time ones queue more
        // than once.
        const auto same = std::find_if(queued.begin(), queued.end(), [&](const auto& other) {
            if (other.signal != signal.signal) {
                return false;
            }
            return signal.code == SI_TIMER
                       ? other.code == SI_TIMER && other.timer == signal.timer
                       : signal.signal < kFirstRealTimeSignal;
        });
        if (same == queued.end()) {
            queued.push_back(signal);
        } else {
            same->ends_process |= signal.ends_process;
            if (signal.code == SI_TIMER) {
                same->overrun += signal.overrun + 1;
            }
        }
        impl_->pending_signals.fetch_or(1ull << (signal.signal - 1), std::memory_order_release);
    }
    // A collector suspends a thread, and the thread may be sitting in
    // rt_sigsuspend waiting to be resumed. Bumping the ticket before the host
    // signal is sent is what makes that wait return: the hook below wakes the
    // futex it sleeps on, and the signal is delivered at its next safe point.
    impl_->signal_ticket.fetch_add(1, std::memory_order_release);
    ::syscall(SYS_futex, &impl_->signal_ticket, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
    // The halt flag is atomic inside dynarmic; it is read where a block hands
    // control back to the dispatcher, which is a safe point. Both the running
    // Jit and the base one are halted: a signal that arrives while the guest
    // sits in a nested call has to reach that call's blocks, and one that
    // arrives between a nested call and the outer run has to reach the outer's.
    if (Dynarmic::A32::Jit* const running = impl_->active_jit.load(std::memory_order_acquire)) {
        running->HaltExecution(HaltReason::UserDefined2);
    }
    if (impl_->base_jit != nullptr) {
        impl_->base_jit->HaltExecution(HaltReason::UserDefined2);
    }
}

bool A32Machine::HasPendingSignal() const {
    const std::uint64_t pending = impl_->pending_signals.load(std::memory_order_acquire);
    if (pending == 0) {
        return false;
    }
    const std::uint64_t blocked = impl_->blocked_signals.load(std::memory_order_acquire);
    return (pending & ~blocked) != 0;
}

void A32Machine::BeginSignalDelivery() {
    impl_->signal_deliveries.fetch_add(1, std::memory_order_acq_rel);
}

void A32Machine::EndSignalDelivery() {
    impl_->signal_deliveries.fetch_sub(1, std::memory_order_acq_rel);
}

bool A32Machine::SignalDeliveryActive() const {
    return impl_->signal_deliveries.load(std::memory_order_acquire) != 0;
}

std::uint64_t A32Machine::BlockedSignals() const {
    return impl_->blocked_signals.load(std::memory_order_acquire);
}

std::uint64_t A32Machine::PendingSignals() const {
    const std::uint64_t blocked = impl_->blocked_signals.load(std::memory_order_acquire);
    return impl_->pending_signals.load(std::memory_order_acquire) & ~blocked;
}

void A32Machine::SetBlockedSignals(std::uint64_t mask) {
    impl_->blocked_signals.store(mask, std::memory_order_release);
}

std::uint32_t A32Machine::SignalTicket() const {
    return impl_->signal_ticket.load(std::memory_order_acquire);
}

bool A32Machine::WaitForSignal(std::uint32_t ticket, std::int64_t timeout_nanoseconds) {
    const auto started = std::chrono::steady_clock::now();
    // Spurious returns are expected -- the host signal that interrupts the wait
    // is not the guest's signal -- so the loop only ends when the ticket moved
    // or the time is up.
    for (;;) {
        const std::uint32_t current = impl_->signal_ticket.load(std::memory_order_acquire);
        if (current != ticket) {
            return true;
        }
        timespec left{};
        if (timeout_nanoseconds >= 0) {
            const std::int64_t nanoseconds =
                timeout_nanoseconds - std::chrono::nanoseconds(
                                          std::chrono::steady_clock::now() - started)
                                          .count();
            if (nanoseconds <= 0) {
                return false;
            }
            left.tv_sec = static_cast<time_t>(nanoseconds / 1000000000LL);
            left.tv_nsec = static_cast<long>(nanoseconds % 1000000000LL);
        }
        ::syscall(SYS_futex, &impl_->signal_ticket, FUTEX_WAIT, current,
                  timeout_nanoseconds < 0 ? nullptr : &left, nullptr, 0);
    }
}

GuestSignalInfo A32Machine::TakePendingSignal(std::uint64_t set) {
    if ((impl_->pending_signals.load(std::memory_order_acquire) & set) == 0) {
        return {};
    }
    const std::lock_guard lock(impl_->signals_mutex);
    auto& queued = impl_->queued_signals;
    // Among signals of one number the oldest goes first.
    auto taken = queued.end();
    for (auto it = queued.begin(); it != queued.end(); ++it) {
        if ((set & (1ull << (it->signal - 1))) != 0 &&
            (taken == queued.end() || it->signal < taken->signal)) {
            taken = it;
        }
    }
    if (taken == queued.end()) {
        return {};
    }
    const GuestSignalInfo signal = *taken;
    queued.erase(taken);
    std::uint64_t pending = 0;
    for (const GuestSignalInfo& other : queued) {
        pending |= 1ull << (other.signal - 1);
    }
    impl_->pending_signals.store(pending, std::memory_order_release);
    return signal;
}

void A32Machine::SetSafePointHandler(SafePointHandler handler) {
    impl_->safe_point_handler = std::move(handler);
}

void A32Machine::CopySafePointHandlerFrom(const A32Machine& other) {
    impl_->safe_point_handler = other.impl_->safe_point_handler;
}

void A32Machine::RunSafePoint() {
    if (!HasPendingSignal()) {
        return;
    }
    if (!impl_->safe_point_handler) {
        return;
    }
    impl_->safe_point_handler(*this);
}

std::uint32_t A32Machine::EnterClonedThread(const std::array<std::uint32_t, 16>& regs,
                                            std::uint32_t entry, std::uint32_t sp,
                                            std::uint32_t tls, bool thumb) {
    Dynarmic::A32::Jit& target = impl_->Current();
    impl_->tls_base = tls;
    impl_->sp = sp;
    auto& registers = target.Regs();
    registers = regs;
    registers[13] = sp;
    registers[15] = entry & ~1u;
    target.SetCpsr(kUserModeCpsr | (thumb ? kThumbBit : 0u));
    return impl_->RunJit(target);
}

void A32Machine::ResetForThread() {
    // Nothing else refers to this machine: its thread stored it in the pool and
    // is gone. Only its own state has to be put back, the code cache stays.
    impl_->stack.resize(1);
    impl_->active_depth.store(1, std::memory_order_release);
    impl_->active_jit.store(impl_->base_jit, std::memory_order_release);
    // A flush from another thread may be walking this machine right now: a
    // pooled machine is still in the registry. The ranges it queues are kept by
    // dynarmic itself and are applied before the next run, so a reset must not
    // drop them -- only the register file and the thread's own state are reset.
    const std::lock_guard jits_lock(impl_->jits_mutex);
    for (auto& jit : impl_->jits) {
        // Clears the register file, CPSR, halt flags and the exclusive state.
        jit->Reset();
    }
    impl_->fault = {};
    impl_->halt_reason = HaltReason{};
    {
        const std::lock_guard signals_lock(impl_->signals_mutex);
        impl_->queued_signals.clear();
        impl_->pending_signals.store(0, std::memory_order_relaxed);
    }
    impl_->signal_deliveries.store(0, std::memory_order_relaxed);
    impl_->blocked_signals.store(0, std::memory_order_relaxed);
    impl_->signal_ticket.store(0, std::memory_order_relaxed);
    impl_->running_tid.store(0, std::memory_order_relaxed);
    impl_->hle_call.store(nullptr, std::memory_order_relaxed);
    impl_->hle_depth = 0;
    impl_->last_syscall.store(0, std::memory_order_relaxed);
    impl_->syscall_count.store(0, std::memory_order_relaxed);
    impl_->tick_budget.store(Impl::kNoBudget, std::memory_order_relaxed);
    impl_->sp = 0;
    impl_->tls_base = 0;
    ClearError();
    ResetStats();
}

void A32Machine::SampleNow() {
    Dynarmic::A32::Jit* const running = impl_->active_jit.load(std::memory_order_acquire);
    if (running == nullptr) {
        return;
    }
    const std::size_t depth = impl_->active_depth.load(std::memory_order_acquire);
    ARMBAT_LOG_INFO("Armbat", "sample: depth=%zu jit=%p pc=0x%08x sp=0x%08x",
                        depth, static_cast<void*>(running), running->Regs()[15],
                        running->Regs()[13]);
    // The register file is the whole point of a sample, and reading it needs no
    // cache flush. Clearing one here used to drop every translated block every
    // five seconds, so the next five seconds were spent recompiling what the
    // previous five had already compiled.
}

std::uint32_t A32Machine::Reg(std::size_t index) const {
    // active_jit, not stack.back(): the watchdog prints the registers of a
    // machine owned by another thread, and `stack` is grown by nesting on the
    // thread that owns it.
    Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire);
    return jit != nullptr ? jit->Regs().at(index) : 0;
}

std::uint32_t* A32Machine::CurrentRegs() {
    Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire);
    return jit != nullptr ? jit->Regs().data() : nullptr;
}

bool A32Machine::ReadGuestWord(std::uint32_t address, std::uint32_t* value) const {
    if (!impl_->arena.IsMapped(address, sizeof(*value))) {
        return false;
    }
    std::memcpy(value, impl_->arena.Ptr(address), sizeof(*value));
    return true;
}

std::vector<std::uint32_t> A32Machine::GuestReturnAddresses(std::uint32_t sp,
                                                            std::uint32_t scan_bytes) const {
    std::vector<std::uint32_t> addresses;
    for (std::uint32_t offset = 0; offset < scan_bytes; offset += 4) {
        std::uint32_t word = 0;
        if (!ReadGuestWord(sp + offset, &word)) {
            break;
        }
        const std::uint32_t target = word & ~1u;
        if (!armbat::IsGuestModuleAddress(target)) {
            continue;
        }
        // A return address is only real when the bytes right before it are a
        // call: that filters out the pointers a frame happens to hold.
        std::uint32_t previous = 0;
        if (!ReadGuestWord(target - 4, &previous)) {
            continue;
        }
        const bool thumb_call = ((previous >> 16) & 0xD000u) == 0xD000u ||
                                ((previous >> 16) & 0xD000u) == 0xC000u;
        const bool thumb_blx_register = ((previous & 0xFF80u) == 0x4780u);
        const bool arm_call = ((previous >> 24) & 0x0Fu) == 0x0Bu;
        if (thumb_call || thumb_blx_register || arm_call) {
            addresses.push_back(word);
        }
    }
    return addresses;
}

void A32Machine::SetReg(std::size_t index, std::uint32_t value) {
    if (index >= 16) {
        return;
    }
    if (Dynarmic::A32::Jit* const jit = impl_->active_jit.load(std::memory_order_acquire)) {
        jit->Regs()[index] = value;
    }
}

void A32Machine::SetTlsBase(std::uint32_t base) { impl_->tls_base = base; }

std::uint32_t A32Machine::TlsBase() const { return impl_->tls_base; }

std::uint64_t A32Machine::RetiredTicks() const {
    // Summed over every Jit: work done in a nested run (a Java callback that
    // came back into a guest image) is work this thread retired.
    std::uint64_t ticks = 0;
    for (const auto& callbacks : impl_->callback_set) {
        ticks += callbacks->RetiredTicks();
    }
    return ticks;
}

void A32Machine::ResetStats() {
    for (const auto& callbacks : impl_->callback_set) {
        callbacks->ResetTicks();
        callbacks->ResetCounters();
        callbacks->ResetRecentPcs();
    }
}

std::uint64_t A32Machine::CallbackReads() const {
    std::uint64_t reads = 0;
    for (const auto& callbacks : impl_->callback_set) {
        reads += callbacks->CallbackReads();
    }
    return reads;
}

std::uint64_t A32Machine::CallbackWrites() const {
    std::uint64_t writes = 0;
    for (const auto& callbacks : impl_->callback_set) {
        writes += callbacks->CallbackWrites();
    }
    return writes;
}

const std::string& A32Machine::LastError() const {
    // A fault inside a nested run is noted on that run's callbacks. Reporting
    // only the base one lost it, and left the base's empty error looking like a
    // clean run.
    for (const auto& callbacks : impl_->callback_set) {
        if (!callbacks->Error().empty()) {
            return callbacks->Error();
        }
    }
    return impl_->callback_set.front()->Error();
}

void A32Machine::ClearError() {
    // Every callbacks object, not only the base one: a stale error on a nested
    // set keeps its own "first error" flag false, and every later fault from
    // there loses the trace and register dump that explains it.
    for (const auto& callbacks : impl_->callback_set) {
        callbacks->ClearError();
    }
}

void A32Machine::NoteSyscall(std::uint32_t number) {
    impl_->last_syscall.store(number, std::memory_order_relaxed);
    impl_->syscall_count.fetch_add(1, std::memory_order_relaxed);
}

std::uint32_t A32Machine::LastSyscall() const {
    return impl_->last_syscall.load(std::memory_order_relaxed);
}

std::uint64_t A32Machine::SyscallCount() const {
    return impl_->syscall_count.load(std::memory_order_relaxed);
}

std::string A32Machine::LastHaltReasonName() const {
    if (impl_->halt_reason == HaltReason::UserDefined1) {
        return "svc";
    }
    if (impl_->halt_reason == HaltReason::UserDefined3) {
        return "stop";
    }
    if (impl_->halt_reason == HaltReason::CacheInvalidation) {
        return "cache-invalidation";
    }
    if (!impl_->halt_reason) {
        // The JIT returns without a reason set from exactly one place: the tick
        // budget ran out between blocks. Reporting "halt=0" here read like a
        // normal exit and hid every watchdog trip.
        return "budget-exhausted";
    }
    return "halt=" + std::to_string(static_cast<std::uint32_t>(impl_->halt_reason));
}

void InvalidateJitCacheRange(std::uint32_t addr, std::size_t len) {
    if (len == 0) {
        return;
    }
    constexpr std::uint64_t kAddressSpace = 1ull << 32;
    const std::uint64_t available = kAddressSpace - addr;
    if (len > available) {
        len = static_cast<std::size_t>(available);
    }
    std::vector<std::shared_ptr<MachineLink>> snapshot;
    {
        const std::lock_guard lock(g_machines_mutex);
        snapshot = g_machines;
    }
    // Outside the registry lock: another thread's flush may run at the same
    // time, and holding the lock for the walk is what made every code rewrite
    // stop every thread.
    for (const std::shared_ptr<MachineLink>& link : snapshot) {
        const std::lock_guard held(link->mutex);
        if (link->machine != nullptr) {
            link->machine->impl_->InvalidateJitRanges(addr, len);
        }
    }
}

void A32Machine::InvalidateCacheRange(std::uint32_t addr, std::size_t len) {
    InvalidateJitCacheRange(addr, len);
}

void A32Machine::SetTickBudget(std::uint64_t ticks) {
    // RunJit reads this at the start of a run and hands each slice the part of
    // it that is left. Setting the callbacks' budget here as well used to be
    // overwritten by the slice budget on the first iteration.
    impl_->tick_budget.store(ticks, std::memory_order_relaxed);
}

void A32Machine::ClearCache() {
    std::vector<std::shared_ptr<MachineLink>> snapshot;
    {
        const std::lock_guard lock(g_machines_mutex);
        snapshot = g_machines;
    }
    for (const std::shared_ptr<MachineLink>& link : snapshot) {
        const std::lock_guard held(link->mutex);
        if (link->machine != nullptr) {
            link->machine->impl_->ClearJitCaches();
        }
    }
}

const A32Machine::Config& A32Machine::Settings() const {
    return impl_->config;
}

std::uint32_t A32Machine::ReturnTrap() const {
    return impl_->return_trap;
}

}  // namespace armbat

