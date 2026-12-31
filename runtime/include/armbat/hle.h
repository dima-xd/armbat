#pragma once

#include <cstddef>
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "armbat/guest_arena.h"

namespace armbat {

class A32Machine;
class GuestApk;
class GuestArena;
class GuestHeap;
class GuestMemory;
class GuestKernel;

// One call from guest code into a host implementation.
class HleCall {
public:
    HleCall(A32Machine& machine, GuestArena& arena);

    // AAPCS argument: r0..r3, then stacked words.
    std::uint32_t Arg(std::size_t index) const;

    void Return(std::uint32_t value);
    void ReturnPair(std::uint32_t first, std::uint32_t second);
    void ReturnQuad(std::uint32_t r0, std::uint32_t r1, std::uint32_t r2, std::uint32_t r3);

    bool CopyIn(std::uint32_t address, void* destination, std::size_t length) const;
    bool CopyOut(std::uint32_t address, const void* source, std::size_t length);
    bool CopyWithin(std::uint32_t destination, std::uint32_t source, std::size_t length);
    bool CompareWithin(std::uint32_t left, std::uint32_t right, std::size_t length, int* result);
    bool Fill(std::uint32_t address, std::uint8_t value, std::size_t length);
    bool Zero(std::uint32_t address, std::size_t length);

    // Copies a NUL-terminated guest string, at most max_length bytes. Returns
    // false when the terminator is not inside that window or the bytes are not
    // mapped: a truncated string is a fault, not a shorter string.
    bool ReadCString(std::uint32_t address, std::string& out, std::size_t max_length) const;

    // Copies the window strncmp is allowed to look at: stops at the terminator or
    // after max_length bytes, whichever comes first. Returns false only when a
    // byte inside that window is unmapped, so a bounded comparison never reads
    // past its limit.
    bool ReadCStringWindow(std::uint32_t address, std::size_t max_length,
                           std::string& out) const;

    // Length of a NUL-terminated guest string, scanned in place: strlen must not
    // allocate a copy of a string that may be megabytes long.
    bool CStringLength(std::uint32_t address, std::uint64_t& length) const;

    // Host view of a mapped guest range, or nullptr when it is not mapped.
    std::byte* Mapped(std::uint32_t address, std::size_t length);

    // Validated guest range that stays locked through the host call.
    GuestArena::ReadLease Lease(std::uint32_t address, std::uint64_t length);
    GuestArena::ReadLease LeaseString(std::uint32_t address,
                                      std::uint64_t max_length = 64ull << 20);
    GuestArena::ReadLease LockForRead();

    // The machine that executed the trap. A handler that has to call back into
    // guest code (pthread_once) needs it.
    A32Machine& Machine() { return machine_; }

    // Guest address of this thread's errno cell. bionic keeps it in slot 2 of
    // the thread pointer block, so it follows the calling thread, not the process.
    std::uint32_t ErrnoCell() const;

private:
    bool ReadString(std::uint32_t address, std::size_t max_length, bool require_terminator,
                    std::string& out) const;

    A32Machine& machine_;
    GuestArena& arena_;
    std::uint32_t* regs_ = nullptr;
};

using HleFunction = std::function<void(HleCall&)>;

// Resolves imported symbols to guest stubs that trap into host code.
//
// Each imported name gets an 8-byte stub: `SVC #id` followed by `BX LR`. Calling
// code jumps there through the PLT/GOT like any other function; the trap runs the
// host implementation and the `BX LR` returns to the caller. SVC #0 stays
// reserved for "halt the JIT".
class HleRegistry {
public:
    HleRegistry(A32Machine& machine, GuestArena& arena, std::uint32_t stub_base);
    ~HleRegistry();

    // Blocks new dispatches and waits for active ones before teardown.
    void CloseDispatch();

    // Maps and fills the stub page, and installs the SVC handler on the machine.
    bool Prepare(std::string* error);

    void Add(std::string name, HleFunction function);

    // Guest memory for an imported *variable* rather than a function, such as
    // `stdout`. The import resolves to the returned address, so guest code can
    // load and store the cell like any other global.
    std::uint32_t AddData(std::string name, std::uint32_t size = 4);

    // Anonymous guest memory of at least `size` bytes, 16-byte aligned. Pages are
    // mapped on demand, so this can be called before Prepare().
    //
    // The data area is a strip between the HLE pages and the guest heap, sized
    // for strings and small array copies. A block it cannot hold -- a 4K screen
    // read through GetIntArrayElements is 32 MiB -- comes from the guest's mmap
    // window, which is wired here once the kernel exists. ReleaseData knows
    // which allocator owns a block, so the caller does not have to.
    std::uint32_t AllocateData(std::uint32_t size);

    void SetGuestMemory(GuestMemory* memory) { memory_ = memory; }

    GuestArena& Arena() { return arena_; }

    // Guest address of the stub for `name`, or 0 if this name is not implemented.
    std::uint32_t Resolve(std::string_view name) const;

    // Name of the most recent HLE call. A hang report is far more useful with the
    // import that was executing than with a bare PC. Returns a copy: the caller
    // is usually another thread, and Dispatch must not hand out a reference to a
    // string it is about to rewrite.
    std::string LastFunctionName() const;

    // The first four arguments of that call: a fault inside an import is almost
    // always a bad pointer in one of these.
    std::array<std::uint32_t, 4> LastFunctionArgs() const;

    // The last few imports, oldest first. A crash deep inside a library is
    // usually explained by which platform calls led to it. With a thread id the
    // list holds only that thread's calls, each prefixed with where it was made.
    std::vector<std::string> RecentFunctions() const;
    std::vector<std::string> RecentFunctions(std::int32_t thread) const;

    // Per-thread tails of the recent-call ring, newest first: one string per
    // thread, "tid: name@pc ...". Used by the hang watchdog.
    std::vector<std::string> ThreadTails(std::size_t per_thread) const;

    // Adds an entry to the same ring from outside the HLE table, so a JNI
    // dispatch interleaves with the imports that led to it. The JNI bridge
    // identifies an env call by its table index, and formatting the index into a
    // string on the guest's own thread made every JNI call allocate and take a
    // lock; the ring keeps the number and the name is rendered on demand.
    void RecordJniCall(std::uint32_t index, std::uint32_t pc);

    // Returns a block to the data area. `address` must be one AllocateData
    // handed out; anything else is ignored. Guest code releases strings through
    // ReleaseStringUTFChars, and without reuse a startup-long conversation
    // between the guest and the framework runs the area dry.
    void ReleaseData(std::uint32_t address);

    std::size_t Count() const { return functions_.size(); }

    // The graphics calls that build a shader or issue a draw, as one compact
    // line of name=count pairs. Counted per function on the call path, read
    // here.
    std::string CallSummary() const;

    // One function's call count, or 0 when it never ran or was never
    // registered. A watchdog that samples this for a group of related calls can
    // tell "the guest is idle" from "the guest is drawing but stuck waiting for
    // something that never arrived", which is the shape of every silent
    // platform-capability failure.
    std::uint32_t CallCount(const char* name) const;

private:
    struct RecentCall;
    bool Dispatch(std::uint32_t svc, A32Machine& machine);
    bool DispatchIndex(std::uint32_t index, A32Machine& machine);
    void CensusCall(std::uint32_t index) const;
    void Record(std::uint32_t index, std::uint32_t pc, bool jni) const;
    std::string DescribeRecent(const RecentCall& entry) const;

    struct DispatchGate;
    A32Machine& machine_;
    GuestArena& arena_;
    std::uint32_t stub_base_;
    std::shared_ptr<DispatchGate> dispatch_gate_;
    // Where blocks too large for the data area come from. Null until the
    // container has built the kernel; such a block then answers null as before.
    GuestMemory* memory_ = nullptr;
    std::uint32_t data_cursor_ = 0;
    std::vector<HleFunction> functions_;
    std::unordered_map<std::string, std::uint32_t> by_name_;
    std::unordered_map<std::string, std::uint32_t> data_by_name_;
    struct DataBlock {
        std::uint32_t address = 0;
        std::uint32_t size = 0;
    };
    std::mutex data_mutex_;
    std::vector<DataBlock> data_free_;
    std::unordered_map<std::uint32_t, std::uint32_t> data_live_;
    // Blocks that came from the mmap window instead of the data area, so
    // ReleaseData can hand them back without a second range search.
    std::unordered_set<std::uint32_t> data_mapped_;
    std::vector<std::string> names_;
    // Prepare() can be called again after more functions are added: the stub
    // page grows with the table, but the SVC handler is installed only once.
    bool handler_installed_ = false;
    // The most recent call, for the watchdog: written by Dispatch and read from
    // another thread, so the fields are atomics instead of a locked snapshot.
    std::atomic<std::uint32_t> last_index_{0xFFFFFFFFu};
    std::array<std::atomic<std::uint32_t>, 4> last_args_{};
    static constexpr std::size_t kRecentCount = 512;
    struct RecentCall {        std::int32_t thread = 0;
        std::uint32_t pc = 0;
        std::uint32_t index = 0;
        bool jni = false;
    };
    // A ring of plain records: formatting a name per call would allocate on the
    // guest's thread, and the hang report is the only reader.
    mutable std::array<RecentCall, kRecentCount> recent_{};
    mutable std::atomic<std::uint64_t> recent_index_{0};
    // Per-function call counts. Allocated when the table is complete; a function
    // added later simply is not counted.
    mutable std::unique_ptr<std::atomic<std::uint32_t>[]> counts_;
    mutable std::size_t counts_size_ = 0;
    // 0: not a graphics call, 1: gl*/egl*, 2: eglSwapBuffers. Computed once
    // per name so the call path does not scan strings on every draw.
    std::vector<std::uint8_t> census_kinds_;
    // The platform shims dispatch by name, and a trampoline always hands over
    // the address of the same name string. Resolving it through a string hash on
    // every GL call is pure overhead, so the address is the key of a direct
    // mapped cache and a hit takes one atomic load. A slot packs
    // (name address << 32) | (index + 1); zero means empty, 0xFFFFFFFF is a
    // name that is not implemented.
    static constexpr std::size_t kNameCacheSlots = 1024;
    mutable std::array<std::atomic<std::uint64_t>, kNameCacheSlots> name_cache_{};
    mutable std::mutex name_cache_mutex_;
};

// The address a guest passed to abort(), recorded so the container can name
// the function it came from. An ARMv7 image has no unwinder here.
void NoteGuestAbort(std::uint32_t return_address);
std::uint32_t LastGuestAbort();

// The Android platform libraries: assets, configuration, window, looper, input
// and EGL. Assets are the platform's own AssetManager, so nothing here needs the
// archive: AAssetManager_fromJava converts the Java object the guest passes.

// The guest's allocator. libjnigraphics copies a Java bitmap into guest memory
// and hands the guest its address, which only the guest heap can provide.
void SetGuestHeap(GuestHeap* heap);

// The guest's address-space manager. A whole APK asset goes here: AAsset_getBuffer
// hands the guest a pointer to megabytes of data that stays valid until the asset
// is closed, and the HLE data area is too small to hold a pack's worth of them.
void SetGuestMemory(GuestMemory* memory);

// The guest kernel owns the descriptors returned by AAsset_openFileDescriptor.
void SetGuestKernel(GuestKernel* kernel);

// The host file behind a path the guest hands to a platform library.
std::string GuestHostFile(const std::string& guest_path);

// The asset-table handle for the Java AssetManager behind a guest object handle,
// converted once per handle; 0 if it cannot be converted. AAssetManager_fromJava
// answers with it, and so does ANativeActivity.assetManager.
std::uint32_t AdoptAssetManager(std::uint32_t object);

void RegisterAndroidFunctions(HleRegistry& registry);

// GLES 2.0 entry points, reached through eglGetProcAddress.
void RegisterGlesFunctions(HleRegistry& registry);

// The host OES and core functions behind the context-dependent GLES extensions
// that this device's GLES libraries do not have, by name; empty when all are there.
std::string MissingHostExtensionCalls();

// Run by glLinkProgram after the guest's link, with the driver's `link`. When the
// driver refused `program` over a uniform declared at two precisions, which the
// drivers of an archive's era accepted, matches them and links again. Declared
// here for tests/gles_precision_test.cpp.
void MatchUniformPrecision(unsigned int program, void (*link)(unsigned int));

// Whether the driver's own GL_VERSION says the context current on this thread
// is ES 3.x. A driver may answer a request for 2.0 with one, and its
// eglQueryContext can still say 2.
bool CurrentContextIsEs3();

// The sensor API (android/sensor.h). The host's own sensors are pumped on a
// thread of the container's and copied into the queues the guest created, so the
// archive sees the device's accelerometer and gyroscope instead of a null
// manager.
void RegisterSensorFunctions(HleRegistry& registry);

// Stops the pump and forgets the guest handles: they point into the arena the
// container is about to release. Called before teardown, like the audio thread.
void StopGuestSensors();

// Registers a container-owned descriptor with a guest looper the way the
// platform attaches its own sources. A sensor queue needs it: its samples sit
// behind a pipe the guest never opened, and the archive's ALooper_pollOnce has to
// wake on it. A looper handle of zero means the calling thread's.
bool AttachGuestLooperSource(std::uint32_t looper, std::uint32_t fd, std::uint32_t ident,
                             std::uint32_t events, std::uint32_t callback, std::uint32_t data);

// Removes that descriptor from every looper. A destroyed queue must not leave a
// source behind: the descriptor number is reused by the next pipe.
void DetachGuestLooperSource(std::uint32_t fd);

// OpenSL ES. The guest holds a 32-bit object whose first word is a table of
// ARMv7 function pointers, so each platform object is proxied by a guest block
// and every method forwards to the platform: states, queue depth, volume and
// callbacks are the real ones, only the ABI is adapted here.
void RegisterOpenslesFunctions(HleRegistry& registry);
void ShutdownOpensles(HleRegistry& registry);

// Runs a guest function on a host thread that owns a guest context. The audio
// engine needs it: OpenSL ES delivers buffer-queue callbacks on a thread of its
// own, and an engine's mixer only refills the queue from there. The container is
// the only place that can hand a host thread a guest context, so it injects the
// runner.
using GuestCallRunner =
    std::function<bool(std::uint32_t entry, const std::vector<std::uint32_t>& args,
                       std::uint32_t* result)>;
void SetGuestCallRunner(GuestCallRunner runner);

// Drives a guest callback from a host thread that may already be inside a
// platform callback (an adopted Android looper) rather than the audio queue.
bool CallGuestFunction(std::uint32_t entry, const std::vector<std::uint32_t>& args,
                       std::uint32_t* result);

// Stops the thread that delivers those callbacks. Called before the container
// tears down the arena that thread runs on.
void StopGuestCallThread();

// Platform logging shims and the minimal compatibility helpers used by the
// embedded helper libraries that load before the guest's own bionic.
void RegisterExtraFunctions(HleRegistry& registry);

// logd drops a process's own lines once it logs faster than its share allows,
// and the lines it drops are the ones that explain a startup problem. A
// diagnostic category that repeats is capped instead: the first `limit` calls
// are logged and the rest are silently counted.
bool LogAllowed(const char* category, unsigned limit);

// Counts of the graphics calls that build a shader and issue a draw, as one
// compact line: whether a program was ever created and a frame ever drawn.
std::string GraphicsCallSummary();

// The count of one platform call by name, 0 when it never ran. The watchdog
// samples it to separate a guest that is idle from one that keeps drawing but
// stopped getting resources.
std::uint32_t GraphicCallCount(const char* name);

// Draws, uploads and queries the container refused because the guest handed it
// a range it never mapped. The refused draw still counts as a draw, so the
// watchdog reports this next to the counters: an engine whose every scene draw
// is dropped looks exactly like an engine that draws nothing at all.
std::uint64_t GraphicsRejectedBuffers();

// The registry a fault report reads: a guest that dies deep inside a library is
// usually explained by the platform calls that led there, and those are only
// known by the registry that recorded them.
void SetDiagnosticRegistry(HleRegistry* registry);

// The last `count` platform calls of one thread, oldest first, each with the
// guest address it was made from. Empty when that thread never made one.
std::vector<std::string> RecentCallsOfThread(std::int32_t thread, std::size_t count);

}  // namespace armbat
