#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace armbat {

class A32Machine;
class GuestArena;

// The arena every guest address is translated through. Registered when the world
// starts: the core patches instructions and reads memory, and both are guest
// addresses that only the arena can resolve.
void DebugAttachArena(GuestArena* arena);

// The debugger's own SVC. Guest code that really uses this number would collide,
// so the immediate is checked together with the pc: a trap is only a trap when
// the address is one the agent patched.
inline constexpr std::uint32_t kDebugSvc = 0x0fdu;

enum class DebugEventKind : std::uint32_t {
    kNamed = 0,
    kStop = 1,
    kBreakpoint = 2,
    kTracepoint = 3,
    kWatch = 4,
};

// One thing that happened to the guest, as the agent will read it. A record is a
// copy: the guest keeps running (or stays parked) while the record waits to be
// fetched, and nothing here points into guest memory.
struct DebugEvent {
    std::uint64_t seq = 0;
    // Wall-clock milliseconds when the record was taken. Without it an event list
    // cannot be matched against the container log, and the order of two writes
    // around a lifecycle call is exactly what a stuck engine has to be read from.
    std::uint64_t wall_ms = 0;
    DebugEventKind kind = DebugEventKind::kNamed;
    std::int32_t tid = 0;
    std::uint32_t address = 0;
    std::uint32_t pc = 0;
    std::uint32_t sp = 0;
    std::uint32_t lr = 0;
    std::uint32_t cpsr = 0;
    // The whole register file, because a half-filled record is what sends the
    // agent back for a second run.
    std::uint32_t regs[16] = {};
    std::uint32_t r0 = 0;
    std::uint32_t r1 = 0;
    std::uint32_t r2 = 0;
    std::uint32_t r3 = 0;
    std::uint32_t r12 = 0;
    // Callers, read from the stack at the moment of the record: by the time the
    // agent asks, the frames may be gone.
    std::uint32_t frames[8] = {};
    std::uint32_t frame_count = 0;
    // Whether `pc` is Thumb code: the agent decodes the instruction at the record
    // and cpsr is the only thing that says which decoder to use.
    bool thumb = false;
    std::uint32_t size = 0;
    bool write = false;
    std::uint32_t old_value = 0;
    std::uint32_t new_value = 0;
    // A hardware watch reports from a fault handler, where the register file is
    // whatever the interrupted thread held: `pc` is the block the fault happened
    // in, not the instruction. The record says so instead of pretending.
    bool approximate = false;
};

// True when the session runs without fastmem (debug.armbat.slowmem=1). Watchpoints
// need every access to pass through the JIT's memory callbacks, and fastmem
// exists to bypass exactly that, so the choice is made before the world starts
// rather than pretended at run time.
bool DebugSlowMemory();

// --- run-loop integration ---------------------------------------------------

// Whether the world is currently stopped by the debugger.
bool DebugStopRequested();

// Whether this machine should stop at the boundary it is standing on. One
// relaxed load while nothing is armed.
bool DebugShouldPark(const A32Machine& machine);

// Blocks the calling guest thread until the agent resumes it. Called from the run
// loop at a slice boundary, where the register file is complete and no guest
// lock is held.
void DebugPark(A32Machine& machine);

// Handles the debugger's SVC. Returns true when the trap was ours and has been
// dealt with; the caller then returns without dispatching the SVC further.
bool DebugHandleTrapSvc(A32Machine& machine, std::uint32_t svc);

// A breakpoint or tracepoint is resumed by executing the instruction that the
// patch replaced exactly once and re-patching it afterwards. That has to happen
// outside the run, so the trap records the address and RunJit asks for it.
bool DebugTakeStepOver(std::uint32_t* address);
void DebugFinishStepOver(std::uint32_t address);

// --- memory instrumentation -------------------------------------------------

// Called from the JIT's memory callbacks. A watchpoint that matches records the
// access and parks the thread, the way a hardware watchpoint does. `value` is the
// value about to be written; a read passes 0.
void DebugNoteAccess(A32Machine& machine, std::uint32_t address, std::uint32_t size, bool write,
                     std::uint64_t value = 0);

// --- commands the server issues --------------------------------------------

// Stops every guest thread that can be stopped, and reports the ones that cannot
// because they are inside a host call that has no boundary. `timeout_ms` bounds
// the wait; a thread that is asleep in futex is not going to arrive.
int DebugRequestStop(int timeout_ms);

void DebugResumeAll();

// Runs `count` instructions on one parked thread (count 0 means "until the next
// slice boundary"), optionally recording where each one went.
bool DebugStepThread(std::int32_t tid, std::uint32_t count, bool trace);

bool DebugAddBreakpoint(std::uint32_t address, bool thumb, bool trace, std::string* error);
bool DebugRemoveBreakpoint(std::uint32_t address);
struct DebugPoint {
    std::uint32_t address = 0;
    bool thumb = false;
    bool trace = false;
};
std::vector<DebugPoint> DebugBreakpoints();

bool DebugAddWatch(std::uint32_t address, std::uint32_t size, bool on_read, bool on_write,
                   bool stop, std::string* error);
bool DebugRemoveWatch(std::uint32_t address);
struct DebugWatch {
    std::uint32_t address = 0;
    std::uint32_t size = 0;
    bool read = false;
    bool write = false;
    // A logging watch records the access and lets the world run; a stopping one
    // parks every thread so the caller can inspect the moment.
    bool stop = false;
    // Software watches go through the JIT's memory callbacks and need fastmem off.
    // Hardware watches protect the arena page and catch the host fault, so they
    // work in a normal session at the cost of page granularity.
    bool hardware = false;
};
std::vector<DebugWatch> DebugWatches();

// A watch that works with fastmem on. The page holding the word is mprotect'ed
// away; the fault it raises is the report. One watch per page, page granularity,
// and the event's `pc` is approximate -- use it to find what touches a variable,
// not to name the exact instruction.
bool DebugAddHardwareWatch(std::uint32_t address, std::uint32_t size, bool on_read, bool on_write,
                           bool stop, std::string* error);
bool DebugRemoveHardwareWatch(std::uint32_t address);

// Whether any page is currently protected, so the run loop can shorten its slice
// and re-arm often enough for the report to be worth something.
bool DebugHardwareWatchesArmed();

// Called at the top of every run-loop iteration: turns faults collected by the
// handler into events and protects the pages again. A relaxed load when nothing is
// armed, which is the normal case.
void DebugRearmWatches();

// Events newer than `seq`, oldest first, capped by the ring.
std::vector<DebugEvent> DebugEventsSince(std::uint64_t seq);
std::uint64_t DebugEventSeq();

// Instruction trace of the last stepped/ traced thread, oldest first.
struct DebugTraceEntry {
    std::uint32_t pc = 0;
    std::uint32_t next = 0;
    std::uint32_t lr = 0;
};
std::vector<DebugTraceEntry> DebugTraceTake();

// The JNI tracer. A property names a class or method substring; every call to a
// matching Java method is written to the log with its arguments. It exists
// because an archive's own failures are swallowed: a catch block that retries a
// call with a null argument leaves nothing behind but a screen that never
// changes, and the argument is the only thing that tells the two cases apart.
bool DebugTraceMatches(const char* method, const char* signature);
void DebugTraceEmit(const std::string& text);

}  // namespace armbat
