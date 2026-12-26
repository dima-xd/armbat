#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/configuration.h>
#include <android/log.h>
#include <android/looper.h>

#include "armbat/log.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_apk.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_heap.h"
#include "armbat/guest_input.h"
#include "armbat/guest_kernel.h"
#include "armbat/guest_memory.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_properties.h"
#include "armbat/frame_diagnostics.h"
#include "armbat/handles.h"
#include "armbat/hle.h"
#include "armbat/image_enhance.h"
#include "armbat/jni_bridge.h"
#include "armbat/perf_stats.h"
#include "armbat/trace.h"

// The Android platform libraries an ARMv7 native activity imports: assets,
// configuration, window, looper, input and EGL. The Java side of the platform
// runs on the host, so these are served here instead of by the framework.
//
// EGL is forwarded to the host implementation: handles are 32-bit on both sides
// and the only data EGL exchanges are int arrays, which are copied across the
// address-space boundary.

namespace armbat {

namespace {

GuestKernel* g_kernel = nullptr;

// The guest's own allocator. libjnigraphics has to hand the guest a buffer it
// can address, and the guest heap is the one allocator that already knows how
// to map pages inside the arena.
GuestHeap* g_heap = nullptr;

// The guest's address-space manager. A whole asset is the one HLE buffer that is
// routinely megabytes: Rovio's themes alone are six, and holding a pack's worth
// of them in the 16 MiB HLE data area ran it dry mid-load, the asset read came
// back empty and the engine took the process down with an uncaught exception.
GuestMemory* g_memory = nullptr;

void Log(const std::string& line) {
    // Per-call platform logging is a trace, not a feature. An engine asks for
    // EGL config attributes thousands of times while it picks a configuration
    // and again on every frame, and the guest's own log shares the container's
    // per-process log quota, so an unbounded trace silences exactly the
    // messages being looked for. Each call name gets a small budget: the first
    // turn of every path stays visible and the total stays bounded.
    static std::mutex mutex;
    static std::unordered_map<std::string, unsigned> counts;
    const std::string name = line.substr(0, line.find('('));
    {
        const std::lock_guard lock(mutex);
        if (++counts[name] > 8) {
            return;
        }
    }
    ARMBAT_LOG_TEXT(LogLevel::Debug, "Armbat", line);
}

// The host window behind a guest handle and one of its dimensions. The window
// belongs to the framework view; the guest only ever learns how big it is.
int WindowExtent(std::uint32_t handle, bool want_height) {
    using Query = int (*)(void*);
    static const Query get_width = [] {
        void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        return library != nullptr
                   ? reinterpret_cast<Query>(::dlsym(library, "ANativeWindow_getWidth"))
                   : nullptr;
    }();
    static const Query get_height = [] {
        void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        return library != nullptr
                   ? reinterpret_cast<Query>(::dlsym(library, "ANativeWindow_getHeight"))
                   : nullptr;
    }();
    void* window = LookupHostHandle(handle);
    const Query query = want_height ? get_height : get_width;
    return (window != nullptr && query != nullptr) ? query(window) : 0;
}

// The window entry points the archive may call on the window it was handed.
// They have to reach the platform's own functions: the pointer the container
// hands around is the framework's window, so a geometry change or a reference
// taken on it acts on the surface the platform composes, exactly as it would
// for a native library of the application.
struct WindowFunctions {
    int (*set_buffers_geometry)(void*, int, int, int) = nullptr;
    void (*acquire)(void*) = nullptr;
    void (*release)(void*) = nullptr;
};

const WindowFunctions& Windows() {
    static const WindowFunctions functions = [] {
        WindowFunctions loaded;
        void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (library == nullptr) {
            return loaded;
        }
        loaded.set_buffers_geometry = reinterpret_cast<int (*)(void*, int, int, int)>(
            ::dlsym(library, "ANativeWindow_setBuffersGeometry"));
        loaded.acquire =
            reinterpret_cast<void (*)(void*)>(::dlsym(library, "ANativeWindow_acquire"));
        loaded.release =
            reinterpret_cast<void (*)(void*)>(::dlsym(library, "ANativeWindow_release"));
        return loaded;
    }();
    return functions;
}

// References the archive itself took on a window handle. A handle always holds
// one reference of its own -- the one the container took when the window was
// registered -- so a release can only give back what an acquire took, never the
// window under a guest that is still drawing on it.
ARMBAT_LOCKABLE(std::mutex, g_window_lock);
std::unordered_map<std::uint32_t, int> g_window_extra;

// ---- assets ---------------------------------------------------------------
//
// The AssetManager is the platform's, not a copy of one. The Java half of the
// archive runs on the host, so the object it passes to AAssetManager_fromJava is
// the real android.content.res.AssetManager, built with the archive's APK as an
// asset path; the entry points below forward to the NDK, and the container keeps
// only what the guest cannot: a host pointer and a host descriptor.
//
// Everything an archive can observe therefore behaves as it does for a native
// library of the framework: the assets/ prefix rules, compression, the open
// modes, ACCESS_BUFFER and the directory iterator. The ZIP reader this replaces
// had to reproduce all of it, and every difference was a way for an archive to
// be handed bytes the platform would not have handed it.

// One open asset. The platform's pointer is the whole state; the buffer cell is
// the guest's view of AAsset_getBuffer.
struct Asset {
    std::string name;
    AAsset* asset = nullptr;
    // AAsset_getBuffer answers with a pointer into the guest's address space
    // that stays valid until the asset is closed, so the copy is made once and
    // released with the handle. Handing out a fresh block per call exhausts the
    // HLE data area after a few dozen assets -- which is what happened when the
    // engine started reading its resource packs.
    std::uint32_t buffer_cell = 0;
    std::uint32_t buffer_size = 0;
    // Whether the buffer came from the guest's mmap window (large assets) or
    // from the HLE data area (the selftest, where no memory manager is wired).
    bool buffer_mapped = false;
    // Handles carry the slot's serial, so a handle the engine kept past
    // AAsset_close cannot address whatever the slot was reused for. The engine
    // holds asset handles in its own structures and touches them from a pool of
    // loading threads; a stale one used to answer with another file's bytes.
    std::uint32_t serial = 0;
    bool closed = false;
    // Held for one operation on this asset. The table lock guards the slot; this
    // one keeps a read off the asset another thread is closing, and keeps two
    // threads' reads on the same asset from interleaving their positions.
    std::mutex mutex;
};

// Slots are never freed once created: a closed one is reused with a new serial,
// so a pointer resolved under the table lock stays valid after the lock is
// dropped. That is what lets an inflate run outside it -- a multi-megabyte
// resource pack must not stop every other thread's asset read, which is exactly
// what a world load does.
std::vector<std::unique_ptr<Asset>> g_assets;

// AAssetManager_fromJava allocates its wrapper and takes a global reference to
// the Java object, so the same object must not be converted twice.
struct ManagerEntry {
    std::uint32_t guest_object = 0;
    AAssetManager* manager = nullptr;
};

std::vector<ManagerEntry> g_managers;

// Every asset entry point can be reached from any guest thread at once: the
// engine reads resource packs on a pool of its own. The vectors here are shared
// state, and an unsynchronised push_back reallocating under another thread's
// read is a use-after-free of the host heap, not a guest error.
// Named for the profiler: every asset open takes this, and a pack being inflated
// while the engine waits for its files is exactly the shape of a startup stall.
ARMBAT_LOCKABLE(std::mutex, g_asset_mutex);

// A handle that leaves the container is a table slot plus one, tagged with the
// slot's serial, and never zero: the guest compares what the platform returned
// with null, and zero is how it spells failure. Slot zero is also the first one
// the reuse in AAssetManager_open hands out, so a raw index made the engine lose
// whole files at random. The vanilla resource pack's manifest was one of them:
// the open answered zero, the engine concluded the pack had no manifest, and the
// pack stack it builds afterwards dereferenced that empty slot.
//
// The serial is what makes reuse safe: slots are recycled, so without it a
// handle kept past AAsset_close silently became the next file that landed in the
// same slot. Sixteen bits of serial is the width of a handle that still fits in
// the 32-bit return register, and a stale handle has to survive 65536 opens to
// be mistaken for a live one.
constexpr std::uint32_t kAssetSlotMask = 0xffff;

std::uint32_t g_asset_serial = 0;

// The slot behind a guest handle, for the asset table. A null handle, a handle
// whose slot was reused, or one the table does not hold becomes an index past
// the end so every existing range check keeps working.
std::size_t HandleSlot(std::uint32_t handle) {
    const std::size_t index = handle & kAssetSlotMask;
    if (index == 0 || index - 1 >= g_assets.size()) {
        return static_cast<std::size_t>(-1);
    }
    if (g_assets[index - 1]->serial != (handle >> 16)) {
        return static_cast<std::size_t>(-1);
    }
    return index - 1;
}

// Asset directories are a flat, append-only list: their handles never point at a
// recycled entry, so the index is all they need.
std::size_t DirSlot(std::uint32_t handle) {
    return handle == 0 ? static_cast<std::size_t>(-1) : handle - 1;
}

// The manager behind a guest handle, or nullptr.
AAssetManager* ManagerOf(std::uint32_t handle) {
    return handle == 0 || handle > g_managers.size() ? nullptr : g_managers[handle - 1].manager;
}

// One asset, resolved and locked. Empty when the handle is stale or the asset is
// already closed; no other asset's lock may be taken while this one is held.
class AssetLock {
public:
    explicit AssetLock(std::uint32_t handle) {
        Asset* candidate = nullptr;
        {
            const std::lock_guard table(g_asset_mutex);
            const std::size_t index = HandleSlot(handle);
            if (index < g_assets.size() && !g_assets[index]->closed) {
                candidate = g_assets[index].get();
            }
        }
        if (candidate == nullptr) {
            return;
        }
        std::unique_lock<std::mutex> held(candidate->mutex);
        // A close may have won the race between the table lookup and the lock.
        if (candidate->closed) {
            return;
        }
        lock_ = std::move(held);
        asset_ = candidate;
    }

    Asset* get() const { return asset_; }

private:
    std::unique_lock<std::mutex> lock_;
    Asset* asset_ = nullptr;
};

// AAssetDir is the platform's iterator plus the guest cell the next name is
// written into: the platform owns the returned string until the next call.
struct AssetDir {
    AAssetDir* dir = nullptr;
    std::uint32_t cell = 0;
};

constexpr std::uint32_t kAssetDirCell = 512;

std::vector<AssetDir> g_asset_dirs;

// ---- looper ---------------------------------------------------------------
//
// A looper belongs to the thread that prepared it, and only that thread polls
// the sources registered on it. Every guest looper is the real Android looper
// of its host thread: ALooper_prepare/forThread wrap the platform object in a
// 32-bit guest handle, and addFd/removeFd/wake/pollOnce go straight to the
// platform. The platform also owns callback dispatch; the only adaptation is
// the 64-bit ALooper pointer and the ARM64-to-ARM32 callback bridge.

struct LooperSource {
    std::uint32_t fd = 0;
    std::uint32_t ident = 0;
    std::uint32_t events = 0;
    std::uint32_t callback = 0;
    std::uint32_t data = 0;
};

struct Looper;

// A source the guest registered on a platform looper. The platform calls
// HostLooperCallback with the key we hand it; the record stays alive until
// the source is removed or the guest callback asks to drop it.
struct HostLooperSource {
    Looper* looper = nullptr;
    LooperSource source;
    std::uintptr_t key = 0;
    std::uint32_t pending_events = 0;
    bool queued = false;
    bool active = true;
};

struct Looper {
    std::uint32_t handle = 0;
    // Every guest looper wraps the real platform looper the calling thread
    // owns. The guest sees a 32-bit handle because a host pointer is 64-bit;
    // registration and polling go straight to the platform.
    ALooper* host_looper = nullptr;
    // Attached and ready sources; g_host_looper_mutex guards both along with
    // the global callback table.
    std::unordered_map<std::uint32_t, std::shared_ptr<HostLooperSource>> host_sources;
    std::deque<std::shared_ptr<HostLooperSource>> pending_sources;
    std::uint32_t guest_refs = 0;
};

struct LooperTable {
    std::mutex mutex;
    std::unordered_map<std::uint32_t, std::unique_ptr<Looper>> by_handle;
    std::uint32_t next_handle = 1;
};

LooperTable& Loopers() {
    // Deliberately leaked: loopers outlive every other static in the container
    // and a thread may still poll one while the process is unwinding.
    static LooperTable* table = new LooperTable();
    return *table;
}

// The looper of the calling thread, or null before ALooper_prepare.
thread_local Looper* g_thread_looper = nullptr;

// Callback data the platform hands back is an opaque pointer; guest pointers
// are 32-bit, so a source's key and its data both fit. The mutex guards the
// global lookup and every looper's host_sources map.
std::mutex g_host_looper_mutex;
std::unordered_map<std::uintptr_t, std::shared_ptr<HostLooperSource>> g_host_looper_sources;
std::uintptr_t g_next_host_looper_source = 1;

// android/looper.h: the answers ALooper_pollOnce and ALooper_pollAll return.
// A loop that switches on these must not mistake a wake for an event: Unity
// reads 1 as LOOPER_ID_INPUT.
constexpr std::int32_t kLooperWake = -1;
constexpr std::int32_t kLooperCallback = -2;
constexpr std::int32_t kLooperError = -4;

Looper* LooperForHandle(std::uint32_t handle) {
    if (handle == 0) {
        return g_thread_looper;
    }
    LooperTable& table = Loopers();
    const std::lock_guard lock(table.mutex);
    const auto it = table.by_handle.find(handle);
    return it == table.by_handle.end() ? nullptr : it->second.get();
}

Looper* WrapHostLooper(ALooper* host) {
    if (host == nullptr) {
        return nullptr;
    }
    LooperTable& table = Loopers();
    Looper* raw = nullptr;
    {
        const std::lock_guard lock(table.mutex);
        const std::uint32_t handle = table.next_handle++;
        auto looper = std::make_unique<Looper>();
        looper->handle = handle;
        looper->host_looper = host;
        // Hold a platform reference for the lifetime of the wrapper.
        ::ALooper_acquire(host);
        raw = looper.get();
        table.by_handle.emplace(handle, std::move(looper));
    }
    g_thread_looper = raw;
    return raw;
}

// Wraps the platform looper the calling thread already has, without creating
// one. The Java main thread owns one from process start, so native code there
// must see the same loop the framework dispatches on.
Looper* AdoptHostLooper() {
    if (g_thread_looper != nullptr) {
        return g_thread_looper;
    }
    return WrapHostLooper(::ALooper_forThread());
}

Looper* PrepareThreadLooper(std::int32_t flags) {
    if (g_thread_looper != nullptr) {
        return g_thread_looper;
    }
    return WrapHostLooper(::ALooper_prepare(static_cast<int>(flags)));
}

// A zero handle names the calling thread's looper, as on the platform. The
// fallback adopts an already prepared platform looper; it never creates one,
// so a thread with no looper still fails the call like it does on a device.
Looper* ResolveThreadLooper(std::uint32_t handle) {
    Looper* looper = LooperForHandle(handle);
    if (looper != nullptr) {
        return looper;
    }
    return handle == 0 ? AdoptHostLooper() : nullptr;
}

// Runs on the owning thread: queue non-callback sources for the next guest
// poll, or invoke the guest callback and drop the source when it returns zero.
int HostLooperCallback(int, int events, void* data) {
    const std::uintptr_t key = reinterpret_cast<std::uintptr_t>(data);
    std::shared_ptr<HostLooperSource> source;
    {
        const std::lock_guard lock(g_host_looper_mutex);
        const auto it = g_host_looper_sources.find(key);
        if (it == g_host_looper_sources.end() || !it->second->active) {
            return 0;
        }
        source = it->second;
        if (source->source.callback == 0) {
            source->pending_events |= static_cast<std::uint32_t>(events);
            if (!source->queued && source->looper != nullptr) {
                source->queued = true;
                source->looper->pending_sources.push_back(source);
            }
            return 1;
        }
    }
    std::uint32_t keep = 0;
    const bool ran =
        CallGuestFunction(source->source.callback,
                          {source->source.fd, static_cast<std::uint32_t>(events), source->source.data},
                          &keep);
    if (ran && keep != 0) {
        return 1;
    }
    {
        const std::lock_guard lock(g_host_looper_mutex);
        source->active = false;
        const auto it = g_host_looper_sources.find(key);
        if (it != g_host_looper_sources.end() && it->second == source) {
            g_host_looper_sources.erase(it);
        }
        if (source->looper != nullptr) {
            const auto entry = source->looper->host_sources.find(source->source.fd);
            if (entry != source->looper->host_sources.end() && entry->second == source) {
                source->looper->host_sources.erase(entry);
            }
        }
    }
    return 0;
}

// One descriptor is one source: re-attaching the same queue replaces the entry
// instead of handing one descriptor to two wakes.
bool LooperAddSource(Looper& looper, const LooperSource& source) {
    if (looper.host_looper == nullptr ||
        (source.callback == 0 && static_cast<std::int32_t>(source.ident) < 0)) {
        return false;
    }
    const std::lock_guard lock(g_host_looper_mutex);
    const auto existing = looper.host_sources.find(source.fd);
    if (existing != looper.host_sources.end()) {
        existing->second->active = false;
        g_host_looper_sources.erase(existing->second->key);
        looper.host_sources.erase(existing);
    }
    auto record = std::make_shared<HostLooperSource>();
    record->looper = &looper;
    record->source = source;
    record->key = g_next_host_looper_source++;
    g_host_looper_sources.emplace(record->key, record);
    looper.host_sources.emplace(source.fd, record);
    const int added = ::ALooper_addFd(
        looper.host_looper, static_cast<int>(source.fd), static_cast<int>(source.ident),
        static_cast<int>(source.events), HostLooperCallback,
        reinterpret_cast<void*>(record->key));
    if (added != 1) {
        record->active = false;
        g_host_looper_sources.erase(record->key);
        const auto it = looper.host_sources.find(source.fd);
        if (it != looper.host_sources.end() && it->second == record) {
            looper.host_sources.erase(it);
        }
        return false;
    }
    return true;
}

bool LooperRemoveSource(Looper& looper, std::uint32_t fd) {
    if (looper.host_looper == nullptr) {
        return false;
    }
    const std::lock_guard lock(g_host_looper_mutex);
    const auto it = looper.host_sources.find(fd);
    if (it == looper.host_sources.end()) {
        return false;
    }
    const std::shared_ptr<HostLooperSource> record = it->second;
    record->active = false;
    g_host_looper_sources.erase(record->key);
    looper.host_sources.erase(it);
    std::erase_if(looper.pending_sources,
                  [&record](const std::shared_ptr<HostLooperSource>& item) {
                      return item == record;
                  });
    return ::ALooper_removeFd(looper.host_looper, static_cast<int>(fd)) == 1;
}

std::shared_ptr<HostLooperSource> TakePendingSource(Looper& looper,
                                                    std::uint32_t* events) {
    const std::lock_guard lock(g_host_looper_mutex);
    while (!looper.pending_sources.empty()) {
        std::shared_ptr<HostLooperSource> source = looper.pending_sources.front();
        looper.pending_sources.pop_front();
        if (!source->queued) {
            continue;
        }
        source->queued = false;
        const auto it = g_host_looper_sources.find(source->key);
        if (!source->active || it == g_host_looper_sources.end() || it->second != source) {
            continue;
        }
        *events = source->pending_events;
        source->pending_events = 0;
        return source;
    }
    return nullptr;
}

// The three out parameters a wait fills in. They describe the source that
// fired, and a loop that dispatches through the cookie reads them instead of
// switching on the ident.
void WritePollResult(HleCall& call, std::int32_t fd, std::int32_t events,
                     std::uint32_t data) {
    if (call.Arg(1) != 0) {
        call.CopyOut(call.Arg(1), &fd, sizeof(fd));
    }
    if (call.Arg(2) != 0) {
        call.CopyOut(call.Arg(2), &events, sizeof(events));
    }
    if (call.Arg(3) != 0) {
        call.CopyOut(call.Arg(3), &data, sizeof(data));
    }
}

// ---- input -----------------------------------------------------------------
//
// A native activity never looks inside an AInputEvent: the platform keeps the
// event in native memory, hands the archive a pointer, and the archive asks the
// AMotionEvent_* family about it. Here the event lives in the guest, in a slot
// of the HLE data area, and the readers decode that layout.

struct GuestInputEvent {
    std::int32_t type;
    std::int32_t source;
    std::int32_t device_id;
    std::int32_t action;
    std::int32_t meta_state;
    std::int32_t flags;
    std::int32_t edge_flags;
    std::int32_t key_code;
    std::int32_t repeat_count;
    std::int32_t scan_code;
    std::int32_t pointer_count;
    std::int32_t reserved;
    // The platform reports both in nanoseconds since boot; the host event
    // carries milliseconds, so the reader scales them.
    std::int64_t down_time;
    std::int64_t event_time;
};
static_assert(sizeof(GuestInputEvent) == 64, "the guest layout is 32-bit");

struct GuestInputPointer {
    std::int32_t id;
    float x;
    float y;
    float raw_x;
    float raw_y;
    float pressure;
    float size;
    float touch_major;
    float touch_minor;
    std::int32_t tool_type;
};
static_assert(sizeof(GuestInputPointer) == 40, "the guest layout is 32-bit");

constexpr std::uint32_t kInputPointers = 16;
constexpr std::uint32_t kInputEventBytes =
    sizeof(GuestInputEvent) + kInputPointers * sizeof(GuestInputPointer);
// A handful of events in flight is all a single consumer ever holds; a queue
// that grows past them is not being drained at all.
constexpr std::uint32_t kInputEventSlots = 8;

struct InputSlot {
    std::uint32_t address = 0;
    bool busy = false;
};

std::vector<InputSlot> g_input_slots;
ARMBAT_LOCKABLE(std::mutex, g_input_mutex);

// One wait on this thread's looper. ALOOPER_POLL_CALLBACK means "a source ran,
// the wait is not over": ALooper_pollAll drains those and only then answers.
std::int32_t PollLooperOnce(HleCall& call, std::int32_t timeout) {
    Looper* looper = ResolveThreadLooper(0);
    if (looper == nullptr) {
        call.Return(static_cast<std::uint32_t>(kLooperError));
        return kLooperError;
    }
    std::uint32_t pending_events = 0;
    if (std::shared_ptr<HostLooperSource> source = TakePendingSource(*looper, &pending_events)) {
        WritePollResult(call, static_cast<std::int32_t>(source->source.fd),
                        static_cast<std::int32_t>(pending_events), source->source.data);
        call.Return(source->source.ident);
        return static_cast<std::int32_t>(source->source.ident);
    }
    // The platform owns the wait and callback dispatch; the bridge maps its
    // proxied non-callback sources back to identifiers for the guest.
    int fd = -1;
    int events = 0;
    void* data = nullptr;
    const int result = ::ALooper_pollOnce(timeout, &fd, &events, &data);
    if (result >= 0) {
        WritePollResult(call, static_cast<std::int32_t>(fd),
                        static_cast<std::int32_t>(events),
                        static_cast<std::uint32_t>(
                            reinterpret_cast<std::uintptr_t>(data)));
    } else if (std::shared_ptr<HostLooperSource> source =
                   TakePendingSource(*looper, &pending_events)) {
        WritePollResult(call, static_cast<std::int32_t>(source->source.fd),
                        static_cast<std::int32_t>(pending_events), source->source.data);
        call.Return(source->source.ident);
        return static_cast<std::int32_t>(source->source.ident);
    } else if (result == kLooperWake) {
        WritePollResult(call, -1, 0, 0);
    }
    call.Return(static_cast<std::uint32_t>(result));
    return result;
}

std::uint32_t StoreInputEvent(HleRegistry& registry, const InputEvent& event) {
    const std::lock_guard lock(g_input_mutex);
    InputSlot* slot = nullptr;
    for (InputSlot& candidate : g_input_slots) {
        if (!candidate.busy) {
            slot = &candidate;
            break;
        }
    }
    if (slot == nullptr) {
        if (g_input_slots.size() >= kInputEventSlots) {
            return 0;
        }
        g_input_slots.push_back(InputSlot{});
        slot = &g_input_slots.back();
        slot->address = registry.AllocateData(kInputEventBytes);
        if (slot->address == 0) {
            g_input_slots.pop_back();
            return 0;
        }
    }
    auto* memory = reinterpret_cast<std::uint8_t*>(registry.Arena().Ptr(slot->address));
    if (memory == nullptr) {
        return 0;
    }
    GuestInputEvent header{};
    header.type = event.type;
    header.source = event.source;
    header.device_id = event.device_id;
    header.action = event.action;
    header.meta_state = event.meta_state;
    header.flags = event.flags;
    header.edge_flags = event.edge_flags;
    header.key_code = event.key_code;
    header.repeat_count = event.repeat_count;
    header.scan_code = event.scan_code;
    header.pointer_count = static_cast<std::int32_t>(std::min<std::size_t>(
        event.pointers.size(), kInputPointers));
    header.down_time = event.down_time;
    header.event_time = event.event_time;
    std::memcpy(memory, &header, sizeof(header));
    for (std::uint32_t index = 0; index < kInputPointers; ++index) {
        GuestInputPointer pointer{};
        if (index < event.pointers.size()) {
            const InputPointer& source = event.pointers[index];
            pointer.id = source.id;
            pointer.x = source.x;
            pointer.y = source.y;
            pointer.raw_x = source.raw_x;
            pointer.raw_y = source.raw_y;
            pointer.pressure = source.pressure;
            pointer.size = source.size;
            pointer.touch_major = source.touch_major;
            pointer.touch_minor = source.touch_minor;
            pointer.tool_type = source.tool_type;
        }
        std::memcpy(memory + sizeof(header) + index * sizeof(pointer), &pointer, sizeof(pointer));
    }
    slot->busy = true;
    return slot->address;
}

void ReleaseInputEvent(std::uint32_t address) {
    if (address == 0) {
        return;
    }
    const std::lock_guard lock(g_input_mutex);
    for (InputSlot& slot : g_input_slots) {
        if (slot.address == address) {
            slot.busy = false;
            return;
        }
    }
}

const GuestInputEvent* InputEventAt(HleCall& call, std::uint32_t address) {
    if (address == 0) {
        return nullptr;
    }
    return reinterpret_cast<const GuestInputEvent*>(
        call.Mapped(address, sizeof(GuestInputEvent)));
}

const GuestInputEvent* MotionEventAt(HleCall& call, std::uint32_t address) {
    const GuestInputEvent* event = InputEventAt(call, address);
    return event != nullptr && event->type == 2 ? event : nullptr;
}

const GuestInputEvent* KeyEventAt(HleCall& call, std::uint32_t address) {
    const GuestInputEvent* event = InputEventAt(call, address);
    return event != nullptr && event->type == 1 ? event : nullptr;
}

const GuestInputPointer* InputPointerAt(HleCall& call, std::uint32_t address,
                                        std::uint32_t index) {
    const GuestInputEvent* event = MotionEventAt(call, address);
    if (event == nullptr || index >= kInputPointers ||
        index >= static_cast<std::uint32_t>(event->pointer_count)) {
        return nullptr;
    }
    const auto* pointers = reinterpret_cast<const GuestInputPointer*>(call.Mapped(
        address + sizeof(GuestInputEvent), sizeof(GuestInputPointer) * kInputPointers));
    return pointers != nullptr ? &pointers[index] : nullptr;
}

void ReturnFloat(HleCall& call, float value) {
    call.Return(std::bit_cast<std::uint32_t>(value));
}

// ---- EGL ------------------------------------------------------------------

void* EglSymbol(const char* name) {
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    return library != nullptr ? dlsym(library, name) : nullptr;
}

std::vector<std::int32_t> ReadInts(HleCall& call, std::uint32_t address, std::size_t limit) {
    std::vector<std::int32_t> values(limit, 0);
    if (address == 0) {
        return {};
    }
    call.CopyIn(address, values.data(), values.size() * sizeof(std::int32_t));
    while (!values.empty() && values.back() == 0) {
        values.pop_back();
    }
    values.push_back(0);
    return values;
}

// ---- bitmap ---------------------------------------------------------------

// android/bitmap.h, spelled out because the container does not link the guest's
// copy of the header. The result codes and the pixel formats are the ABI a
// caller switches on: Corona drops every bitmap whose format it cannot name,
// which is why the numbers have to be libjnigraphics' own and not a local enum.
constexpr std::uint32_t kBitmapFormatNone = 0;
constexpr std::uint32_t kBitmapFormatRgba8888 = 1;
constexpr std::uint32_t kBitmapFormatRgb565 = 4;
constexpr std::uint32_t kBitmapFormatRgba4444 = 7;
constexpr std::uint32_t kBitmapFormatA8 = 8;
constexpr std::uint32_t kBitmapFormatRgbaF16 = 9;
constexpr std::uint32_t kBitmapFormatRgba1010102 = 10;

constexpr std::uint32_t kBitmapBadParameter = 0xFFFFFFFFu;     // -1
constexpr std::uint32_t kBitmapJniException = 0xFFFFFFFEu;     // -2
constexpr std::uint32_t kBitmapAllocationFailed = 0xFFFFFFFDu; // -3

struct BitmapInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t stride = 0;
    std::uint32_t format = kBitmapFormatNone;
};

std::string HostString(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return {};
    }
    const char* text = env->GetStringUTFChars(value, nullptr);
    if (text == nullptr) {
        return {};
    }
    std::string copy(text);
    env->ReleaseStringUTFChars(value, text);
    return copy;
}

// The Java pixel layout in the platform numbering. Bitmap.Config is an enum
// whose name is the only stable way to read it: the constants are ordinary
// static fields, but comparing their names keeps this free of cached ids that
// have to be a global reference each.
std::uint32_t BitmapFormatOf(JNIEnv* env, jobject value) {
    if (value == nullptr) {
        return kBitmapFormatNone;
    }
    jclass config = env->GetObjectClass(value);
    if (config == nullptr) {
        env->ExceptionClear();
        return kBitmapFormatNone;
    }
    std::string name;
    const jmethodID name_of = env->GetMethodID(config, "name", "()Ljava/lang/String;");
    if (name_of != nullptr) {
        auto* text = static_cast<jstring>(env->CallObjectMethod(value, name_of));
        if (text != nullptr) {
            name = HostString(env, text);
            env->DeleteLocalRef(text);
        }
    }
    env->DeleteLocalRef(config);
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return kBitmapFormatNone;
    }
    if (name == "ARGB_8888") {
        return kBitmapFormatRgba8888;
    }
    if (name == "RGB_565") {
        return kBitmapFormatRgb565;
    }
    if (name == "RGBA_4444") {
        return kBitmapFormatRgba4444;
    }
    if (name == "ALPHA_8") {
        return kBitmapFormatA8;
    }
    if (name == "RGBA_F16") {
        return kBitmapFormatRgbaF16;
    }
    if (name == "RGBA_1010102") {
        return kBitmapFormatRgba1010102;
    }
    // HARDWARE has no addressable pixels, and libjnigraphics reports it as
    // "no format" too, which makes the caller skip the copy instead of reading
    // a buffer that does not exist.
    return kBitmapFormatNone;
}

bool ReadBitmapInfo(JNIEnv* env, jobject bitmap, BitmapInfo* info) {
    jclass bitmap_class = env->GetObjectClass(bitmap);
    if (bitmap_class == nullptr) {
        env->ExceptionClear();
        return false;
    }
    const jmethodID get_width = env->GetMethodID(bitmap_class, "getWidth", "()I");
    const jmethodID get_height = env->GetMethodID(bitmap_class, "getHeight", "()I");
    const jmethodID get_stride = env->GetMethodID(bitmap_class, "getRowBytes", "()I");
    const jmethodID get_config = env->GetMethodID(bitmap_class, "getConfig",
                                                  "()Landroid/graphics/Bitmap$Config;");
    if (get_width == nullptr || get_height == nullptr || get_stride == nullptr ||
        get_config == nullptr) {
        env->ExceptionClear();
        env->DeleteLocalRef(bitmap_class);
        return false;
    }
    info->width = static_cast<std::uint32_t>(env->CallIntMethod(bitmap, get_width));
    info->height = static_cast<std::uint32_t>(env->CallIntMethod(bitmap, get_height));
    info->stride = static_cast<std::uint32_t>(env->CallIntMethod(bitmap, get_stride));
    jobject config = env->CallObjectMethod(bitmap, get_config);
    info->format = BitmapFormatOf(env, config);
    if (config != nullptr) {
        env->DeleteLocalRef(config);
    }
    env->DeleteLocalRef(bitmap_class);
    if (env->ExceptionCheck() != JNI_FALSE) {
        env->ExceptionClear();
        return false;
    }
    return info->width != 0 && info->height != 0 && info->stride != 0;
}

// A buffer libjnigraphics lent the guest. libjnigraphics on a device returns a
// pointer into the Java bitmap's own pixels, but that allocation is a host
// address the guest cannot reach: the two address spaces are only the same on a
// device. Here the pixels are copied into the guest heap instead, one buffer per
// locked bitmap, and the guest is handed that address.
struct BitmapLock {
    std::uint32_t address = 0;
    std::uint32_t bytes = 0;
    jobject bitmap = nullptr;  // strong reference, released on unlock
};

ARMBAT_LOCKABLE(std::mutex, g_bitmap_mutex);
std::vector<BitmapLock> g_bitmap_locks;

// Caller holds g_bitmap_mutex. Objects are compared rather than handles: the
// bridge hands out a fresh handle for every call, so lock and unlock of the same
// bitmap need not arrive with the same number.
std::size_t FindBitmapLock(JNIEnv* env, jobject bitmap) {
    for (std::size_t index = 0; index < g_bitmap_locks.size(); ++index) {
        if (env->IsSameObject(g_bitmap_locks[index].bitmap, bitmap) != JNI_FALSE) {
            return index;
        }
    }
    return g_bitmap_locks.size();
}

// The guest's AConfiguration handles, each backed by a host AConfiguration.
// Every entry point holds the lock across its host call, so a delete on another
// thread cannot free a configuration in use.
ARMBAT_LOCKABLE(std::mutex, g_configuration_mutex);
std::unordered_map<std::uint32_t, AConfiguration*> g_configurations;

// Caller holds g_configuration_mutex. Null for a handle the table does not hold.
AConfiguration* ConfigurationOf(std::uint32_t cell) {
    const auto found = g_configurations.find(cell);
    return found != g_configurations.end() ? found->second : nullptr;
}

// One argument of a forwarded call, read from its guest register. A guest
// AConfiguration* is a handle and becomes the host configuration behind it. A
// language or country code stays in guest memory and the host reads or writes
// its two bytes in place. `known` drops to false for a handle the table does
// not hold or a code that is not mapped.
template <typename T>
T ConfigurationArgument(HleCall& call, std::size_t index, bool& known) {
    const std::uint32_t word = call.Arg(index);
    if constexpr (std::is_same_v<T, AConfiguration*>) {
        AConfiguration* const config = ConfigurationOf(word);
        known = known && config != nullptr;
        return config;
    } else if constexpr (std::is_same_v<T, char*> || std::is_same_v<T, const char*>) {
        const T code = reinterpret_cast<T>(call.Mapped(word, 2));
        known = known && code != nullptr;
        return code;
    } else {
        static_assert(std::is_same_v<T, std::int32_t>);
        return static_cast<std::int32_t>(word);
    }
}

// Calls the host's own function with the guest's arguments. An argument that
// cannot be translated never reaches the host: the call answers zero, as a
// fresh configuration reads.
template <typename R, typename... A>
void ForwardConfiguration(R (*function)(A...), HleCall& call) {
    const std::lock_guard lock(g_configuration_mutex);
    bool known = true;
    const auto arguments = [&]<std::size_t... I>(std::index_sequence<I...>) {
        return std::tuple<A...>{ConfigurationArgument<A>(call, I, known)...};
    }(std::index_sequence_for<A...>{});
    if constexpr (std::is_void_v<R>) {
        if (known) {
            std::apply(function, arguments);
        }
    } else {
        call.Return(known ? static_cast<std::uint32_t>(std::apply(function, arguments)) : 0);
    }
}

// The HLE handler for one host function.
template <auto Function>
void ConfigurationProxy(HleCall& call) {
    ForwardConfiguration(Function, call);
}

// AConfiguration_diff cut to the bits API 24 reports, ACONFIGURATION_MCC
// through ACONFIGURATION_SCREEN_ROUND. This host adds colour mode and
// grammatical gender, which a guest of that level cannot name.
std::int32_t GuestDiff(AConfiguration* first, AConfiguration* second) {
    return AConfiguration_diff(first, second) & 0xffff;
}

// The API level the guest is told it runs on. A configuration the host fills
// names this phone's level instead, contradicting ro.build.version.sdk.
std::int32_t GuestSdkVersion() {
    static const std::int32_t sdk = [] {
        std::string value;
        ResolveGuestProperty("ro.build.version.sdk", &value);
        return static_cast<std::int32_t>(std::strtol(value.c_str(), nullptr, 10));
    }();
    return sdk;
}

}  // namespace

void SetGuestHeap(GuestHeap* heap) { g_heap = heap; }
void SetGuestMemory(GuestMemory* memory) { g_memory = memory; }
void SetGuestKernel(GuestKernel* kernel) { g_kernel = kernel; }

std::string GuestHostFile(const std::string& guest_path) {
    return g_kernel != nullptr ? g_kernel->HostFile(guest_path) : guest_path;
}

bool AttachGuestLooperSource(std::uint32_t looper_handle, std::uint32_t fd, std::uint32_t ident,
                             std::uint32_t events, std::uint32_t callback, std::uint32_t data) {
    Looper* looper = ResolveThreadLooper(looper_handle);
    if (looper == nullptr) {
        return false;
    }
    return LooperAddSource(*looper, LooperSource{fd, ident, events, callback, data});
}

void DetachGuestLooperSource(std::uint32_t fd) {
    // The descriptor leaves every looper, for the same reason the input queue
    // does: a number the kernel reuses must not answer a stale source.
    LooperTable& table = Loopers();
    const std::lock_guard lock(table.mutex);
    for (auto& entry : table.by_handle) {
        LooperRemoveSource(*entry.second, fd);
    }
}

std::uint32_t AdoptAssetManager(std::uint32_t object) {
    if (object != 0) {
        const std::lock_guard table(g_asset_mutex);
        for (std::size_t i = 0; i < g_managers.size(); ++i) {
            if (g_managers[i].guest_object == object) {
                return static_cast<std::uint32_t>(i) + 1;
            }
        }
    }
    JniBridge* const bridge = CurrentJniBridge();
    JNIEnv* const env = bridge != nullptr ? bridge->HostEnvironment() : nullptr;
    jobject const java_manager = bridge != nullptr ? bridge->ResolveGuestObject(object) : nullptr;
    AAssetManager* const manager = env != nullptr && java_manager != nullptr
                                       ? AAssetManager_fromJava(env, java_manager)
                                       : nullptr;
    if (manager == nullptr) {
        Log("asset: AAssetManager_fromJava failed");
        return 0;
    }
    const std::lock_guard table(g_asset_mutex);
    g_managers.push_back(ManagerEntry{object, manager});
    return static_cast<std::uint32_t>(g_managers.size());
}

void RegisterAndroidFunctions(HleRegistry& registry) {
    // ---- AAssetManager ----------------------------------------------------
    //
    // The archive hands the Java AssetManager to its own native code, and that
    // object is the platform's: it was built with the archive's APK as an asset
    // path. Converting it through the platform is what makes the rest of this
    // section the framework's behaviour instead of a copy of it.
    registry.Add("AAssetManager_fromJava",
                 [](HleCall& call) { call.Return(AdoptAssetManager(call.Arg(1))); });
    registry.Add("AAssetManager_open", [](HleCall& call) {
        std::string name;
        if (!call.ReadCString(call.Arg(1), name, 4096)) {
            call.Return(0);
            return;
        }
        AAssetManager* manager = nullptr;
        {
            const std::lock_guard table(g_asset_mutex);
            manager = ManagerOf(call.Arg(0));
        }
        // Outside the table lock: opening a compressed entry inflates it, and the
        // biggest asset in the archive must not stop every other thread's read.
        // The platform reads the archive with pread, so the descriptor's position
        // is not shared state either. The zone makes that read visible on the
        // timeline: a pack that takes milliseconds names itself.
        AAsset* opened = nullptr;
        {
            ARMBAT_ZONE("asset.open");
            opened = manager != nullptr
                         ? AAssetManager_open(manager, name.c_str(),
                                              static_cast<int>(call.Arg(2)))
                         : nullptr;
        }
        if (opened == nullptr) {
            // Distinct names only: the engine probes the same optional files
            // (import locks, saved manifests, upgrade reports) in every pack, so
            // a repeat is noise while a name never seen before is a fact.
            static std::mutex missing_mutex;
            static std::set<std::string> missing;
            bool first = false;
            {
                const std::lock_guard lock(missing_mutex);
                first = missing.size() < 200 && missing.insert(name).second;
            }
            if (first) {
                Log("asset: cannot open " + name);
            }
            call.Return(0);
            return;
        }
        const std::uint64_t length = AAsset_getLength64(opened);
        const std::lock_guard table(g_asset_mutex);
        // A closed slot is a free one. The engine opens thousands of assets and
        // closes them as it goes, so without reuse the table grows with every
        // file the archive holds.
        std::size_t slot = g_assets.size();
        for (std::size_t i = 0; i < g_assets.size(); ++i) {
            if (g_assets[i]->closed) {
                slot = i;
                break;
            }
        }
        // The slot index has sixteen bits in the handle. Reaching the limit would
        // take more assets open at once than the platform has descriptors, and
        // aliasing two of them is worse than answering failure.
        if (slot >= kAssetSlotMask) {
            AAsset_close(opened);
            Log("asset: too many assets open at once");
            call.Return(0);
            return;
        }
        if (slot == g_assets.size()) {
            g_assets.push_back(std::make_unique<Asset>());
        }
        Asset& asset = *g_assets[slot];
        asset.name = name;
        asset.asset = opened;
        asset.buffer_cell = 0;
        asset.buffer_size = 0;
        asset.buffer_mapped = false;
        asset.closed = false;
        g_asset_serial = g_asset_serial % kAssetSlotMask + 1;
        asset.serial = g_asset_serial;
        // The counterpart of the missing-name line above: an asset the engine did
        // read, so a file the log never mentions is tellable from one that failed.
        if (LogAllowed("asset-opened", 60)) {
            Log("asset: opened " + name + " (" + std::to_string(length) + " bytes)");
        }
        call.Return((asset.serial << 16) | (static_cast<std::uint32_t>(slot) + 1u));
    });
    registry.Add("AAsset_getLength", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        // The guest's off_t is 32 bits wide: the platform's 64-bit answer is
        // truncated exactly as it would be at the boundary of its own ABI.
        const std::int64_t length = asset.get() != nullptr ? AAsset_getLength64(asset.get()->asset) : 0;
        call.Return(static_cast<std::uint32_t>(length));
    });
    registry.Add("AAsset_getRemainingLength", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        const std::int64_t left =
            asset.get() != nullptr ? AAsset_getRemainingLength64(asset.get()->asset) : 0;
        call.Return(static_cast<std::uint32_t>(left));
    });
    registry.Add("AAsset_getLength64", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        const std::int64_t length = asset.get() != nullptr ? AAsset_getLength64(asset.get()->asset) : 0;
        const std::uint64_t value = static_cast<std::uint64_t>(length);
        call.ReturnPair(static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(value >> 32));
    });
    registry.Add("AAsset_getRemainingLength64", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        const std::int64_t left =
            asset.get() != nullptr ? AAsset_getRemainingLength64(asset.get()->asset) : 0;
        const std::uint64_t value = static_cast<std::uint64_t>(left);
        call.ReturnPair(static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(value >> 32));
    });
    registry.Add("AAsset_read", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        const std::uint32_t address = call.Arg(1);
        const std::uint32_t wanted = call.Arg(2);
        if (wanted == 0) {
            call.Return(0);
            return;
        }
        // The platform reads into a host pointer, and the guest's memory is host
        // memory behind the arena, so the guest's buffer is handed over as it is
        // -- in the longest run the container may copy into, which a page the
        // guest protected ends. That is the kernel's read() rule, and it keeps
        // the copy out of a staging buffer: a resource pack is megabytes.
        if (g_memory == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        GuestArena& arena = g_memory->Arena();
        std::uint32_t total = 0;
        // Bounded by the request: the run of writable pages a heap buffer sits
        // in is the whole heap long, and walking past `wanted` measured it on
        // every asset read.
        const std::uint64_t wanted_end = static_cast<std::uint64_t>(address) + wanted;
        while (total < wanted) {
            const std::uint32_t cursor = address + total;
            const std::uint64_t end = arena.AccessibleEnd(cursor, wanted_end);
            if (end == 0) {
                if (total == 0) {
                    // Android would have faulted the store. Answering the count
                    // would hand the caller bytes that were never written, and
                    // the position would move past data nobody received.
                    Log("asset: read of " + std::to_string(wanted) + " bytes into unmapped memory");
                    call.Return(static_cast<std::uint32_t>(-1));
                    return;
                }
                break;
            }
            const std::uint32_t span = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(end - cursor, wanted - total));
            const std::int64_t got = AAsset_read(asset.get()->asset, arena.Ptr(cursor), span);
            if (got <= 0) {
                if (total == 0) {
                    call.Return(static_cast<std::uint32_t>(static_cast<std::int32_t>(got)));
                    return;
                }
                break;
            }
            total += static_cast<std::uint32_t>(got);
            if (static_cast<std::uint32_t>(got) < span) {
                break;
            }
        }
        call.Return(total);
    });
    registry.Add("AAsset_seek", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        const std::int64_t position = AAsset_seek64(asset.get()->asset,
                                                    static_cast<std::int32_t>(call.Arg(1)),
                                                    static_cast<int>(call.Arg(2)));
        call.Return(position < 0 ? static_cast<std::uint32_t>(-1)
                                 : static_cast<std::uint32_t>(position));
    });
    registry.Add("AAsset_seek64", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr) {
            call.ReturnPair(static_cast<std::uint32_t>(-1), static_cast<std::uint32_t>(-1));
            return;
        }
        const std::uint64_t bits = static_cast<std::uint64_t>(call.Arg(1)) |
                                   (static_cast<std::uint64_t>(call.Arg(2)) << 32);
        const std::int64_t offset = std::bit_cast<std::int64_t>(bits);
        const std::int64_t position =
            AAsset_seek64(asset.get()->asset, offset, static_cast<int>(call.Arg(3)));
        if (position < 0) {
            call.ReturnPair(static_cast<std::uint32_t>(-1), static_cast<std::uint32_t>(-1));
            return;
        }
        const std::uint64_t value = static_cast<std::uint64_t>(position);
        call.ReturnPair(static_cast<std::uint32_t>(value), static_cast<std::uint32_t>(value >> 32));
    });
    registry.Add("AAsset_openFileDescriptor64", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr || g_kernel == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        off64_t start = 0;
        off64_t length = 0;
        const int descriptor = AAsset_openFileDescriptor64(asset.get()->asset, &start, &length);
        if (descriptor < 0) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        const std::uint64_t start64 = static_cast<std::uint64_t>(start);
        const std::uint64_t length64 = static_cast<std::uint64_t>(length);
        if (call.Arg(1) == 0 || call.Arg(2) == 0 ||
            !call.CopyOut(call.Arg(1), &start64, sizeof(start64)) ||
            !call.CopyOut(call.Arg(2), &length64, sizeof(length64))) {
            ::close(descriptor);
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        g_kernel->RegisterGuestFd(descriptor);
        call.Return(static_cast<std::uint32_t>(descriptor));
    });
    registry.Add("AAsset_openFileDescriptor", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr || g_kernel == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        off64_t start = 0;
        off64_t length = 0;
        const int descriptor = AAsset_openFileDescriptor64(asset.get()->asset, &start, &length);
        if (descriptor < 0) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        // The legacy ARM ABI uses 32-bit off_t. Android documents that these
        // fields are truncated for large offsets; callers needing full ranges
        // use AAsset_openFileDescriptor64.
        const std::uint32_t start32 = static_cast<std::uint32_t>(start);
        const std::uint32_t length32 = static_cast<std::uint32_t>(length);
        if (call.Arg(1) == 0 || call.Arg(2) == 0 ||
            !call.CopyOut(call.Arg(1), &start32, sizeof(start32)) ||
            !call.CopyOut(call.Arg(2), &length32, sizeof(length32))) {
            ::close(descriptor);
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        g_kernel->RegisterGuestFd(descriptor);
        call.Return(static_cast<std::uint32_t>(descriptor));
    });
    registry.Add("AAsset_isAllocated", [](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        call.Return(asset.get() != nullptr && AAsset_isAllocated(asset.get()->asset) ? 1 : 0);
    });
    registry.Add("AAsset_getBuffer", [&registry](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr) {
            call.Return(0);
            return;
        }
        Asset& holder = *asset.get();
        if (holder.buffer_cell == 0) {
            // The platform's own buffer: either a window into the mapped APK or
            // the one it inflated when the asset was opened. An asset it did not
            // buffer answers null here, which is exactly what the guest would get
            // from the platform.
            const void* const source = AAsset_getBuffer(holder.asset);
            const std::int64_t length = AAsset_getLength64(holder.asset);
            if (source == nullptr || length <= 0) {
                call.Return(0);
                return;
            }
            const auto bytes = static_cast<std::uint32_t>(length);
            // The buffer outlives the call, so it cannot be a temporary: the
            // engine keeps the pointer until AAsset_close. It is mapped in the
            // guest's mmap window, which is the only part of the address space
            // sized for a whole resource pack, and falls back to the HLE data
            // area for platforms where the container wires no memory manager.
            std::uint32_t cell = 0;
            if (g_memory != nullptr) {
                cell = g_memory->Anonymous(bytes);
                holder.buffer_mapped = cell != 0;
            }
            if (cell == 0) {
                cell = registry.AllocateData(bytes);
                holder.buffer_mapped = false;
            }
            if (cell == 0) {
                call.Return(0);
                return;
            }
            holder.buffer_cell = cell;
            holder.buffer_size = bytes;
            if (!call.CopyOut(holder.buffer_cell, source, bytes)) {
                // The pointer handed out here is never revisited, so a copy that
                // silently did nothing would look like an asset made of zeros.
                Log("asset: buffer of " + std::to_string(bytes) + " bytes could not be filled");
                if (holder.buffer_mapped && g_memory != nullptr) {
                    g_memory->ReleaseAnonymous(holder.buffer_cell, bytes);
                } else {
                    registry.ReleaseData(holder.buffer_cell);
                }
                holder.buffer_cell = 0;
                holder.buffer_size = 0;
                holder.buffer_mapped = false;
                call.Return(0);
                return;
            }
        }
        call.Return(holder.buffer_cell);
    });
    registry.Add("AAsset_close", [&registry](HleCall& call) {
        const AssetLock asset(call.Arg(0));
        if (asset.get() == nullptr) {
            return;
        }
        Asset& holder = *asset.get();
        if (holder.buffer_cell != 0) {
            if (holder.buffer_mapped && g_memory != nullptr) {
                g_memory->ReleaseAnonymous(holder.buffer_cell, holder.buffer_size);
            } else {
                registry.ReleaseData(holder.buffer_cell);
            }
            holder.buffer_cell = 0;
            holder.buffer_size = 0;
            holder.buffer_mapped = false;
        }
        if (holder.asset != nullptr) {
            AAsset_close(holder.asset);
            holder.asset = nullptr;
        }
        holder.closed = true;
        holder.name.clear();
    });
    registry.Add("AAssetManager_openDir", [](HleCall& call) {
        std::string name;
        if (!call.ReadCString(call.Arg(1), name, 4096)) {
            call.Return(0);
            return;
        }
        AAssetManager* manager = nullptr;
        {
            const std::lock_guard table(g_asset_mutex);
            manager = ManagerOf(call.Arg(0));
        }
        if (manager == nullptr) {
            call.Return(0);
            return;
        }
        AssetDir dir;
        dir.dir = AAssetManager_openDir(manager, name.c_str());
        const std::lock_guard table(g_asset_mutex);
        g_asset_dirs.push_back(dir);
        call.Return(static_cast<std::uint32_t>(g_asset_dirs.size()));
    });
    registry.Add("AAssetDir_getNextFileName", [&registry](HleCall& call) {
        const std::lock_guard table(g_asset_mutex);
        const std::size_t index = DirSlot(call.Arg(0));
        if (index >= g_asset_dirs.size() || g_asset_dirs[index].dir == nullptr) {
            call.Return(0);
            return;
        }
        AssetDir& dir = g_asset_dirs[index];
        const char* const name = AAssetDir_getNextFileName(dir.dir);
        if (name == nullptr) {
            call.Return(0);
            return;
        }
        const std::string text(name);
        if (dir.cell == 0) {
            dir.cell = registry.AllocateData(kAssetDirCell);
        }
        if (dir.cell == 0) {
            call.Return(0);
            return;
        }
        const std::size_t length = std::min<std::size_t>(text.size(), kAssetDirCell - 1);
        call.CopyOut(dir.cell, text.data(), length);
        const char terminator = 0;
        call.CopyOut(dir.cell + static_cast<std::uint32_t>(length), &terminator, 1);
        call.Return(dir.cell);
    });
    registry.Add("AAssetDir_rewind", [](HleCall& call) {
        const std::lock_guard table(g_asset_mutex);
        const std::size_t index = DirSlot(call.Arg(0));
        if (index < g_asset_dirs.size() && g_asset_dirs[index].dir != nullptr) {
            AAssetDir_rewind(g_asset_dirs[index].dir);
        }
    });
    registry.Add("AAssetDir_close", [&registry](HleCall& call) {
        const std::lock_guard table(g_asset_mutex);
        const std::size_t index = DirSlot(call.Arg(0));
        if (index >= g_asset_dirs.size()) {
            return;
        }
        AssetDir& dir = g_asset_dirs[index];
        if (dir.dir != nullptr) {
            AAssetDir_close(dir.dir);
            dir.dir = nullptr;
        }
        if (dir.cell != 0) {
            registry.ReleaseData(dir.cell);
            dir.cell = 0;
        }
    });

    // ---- AConfiguration ---------------------------------------------------
    // Each guest configuration is a host one, so the platform stores, compares
    // and fills every field. The archive's AssetManager is configured for the
    // guest's screen (ApkResources.kt): native code reads what its Java reads.
    registry.Add("AConfiguration_new", [&registry](HleCall& call) {
        AConfiguration* const config = AConfiguration_new();
        const std::uint32_t cell = config != nullptr ? registry.AllocateData(8) : 0;
        if (cell == 0) {
            if (config != nullptr) {
                AConfiguration_delete(config);
            }
            call.Return(0);
            return;
        }
        const std::lock_guard lock(g_configuration_mutex);
        g_configurations[cell] = config;
        call.Return(cell);
    });
    registry.Add("AConfiguration_delete", [&registry](HleCall& call) {
        AConfiguration* config = nullptr;
        {
            const std::lock_guard lock(g_configuration_mutex);
            const auto found = g_configurations.find(call.Arg(0));
            if (found == g_configurations.end()) {
                return;
            }
            config = found->second;
            g_configurations.erase(found);
        }
        AConfiguration_delete(config);
        registry.ReleaseData(call.Arg(0));
    });
    registry.Add("AConfiguration_fromAssetManager", [](HleCall& call) {
        AAssetManager* manager = nullptr;
        {
            const std::lock_guard table(g_asset_mutex);
            manager = ManagerOf(call.Arg(1));
        }
        const std::lock_guard lock(g_configuration_mutex);
        AConfiguration* const config = ConfigurationOf(call.Arg(0));
        if (config == nullptr || manager == nullptr) {
            return;
        }
        AConfiguration_fromAssetManager(config, manager);
        AConfiguration_setSdkVersion(config, GuestSdkVersion());
    });
    registry.Add("AConfiguration_isBetterThan", [](HleCall& call) {
        const std::lock_guard lock(g_configuration_mutex);
        AConfiguration* const base = ConfigurationOf(call.Arg(0));
        AConfiguration* const test = ConfigurationOf(call.Arg(1));
        // A null request is legal: the platform then ranks by specificity alone.
        AConfiguration* const requested = ConfigurationOf(call.Arg(2));
        const bool known = base != nullptr && test != nullptr &&
                           (requested != nullptr || call.Arg(2) == 0);
        call.Return(known ? static_cast<std::uint32_t>(
                                AConfiguration_isBetterThan(base, test, requested))
                          : 0);
    });
    // Everything else is the host's own function behind the proxy.
    static constexpr std::pair<const char*, void (*)(HleCall&)> kForwarded[] = {
        {"AConfiguration_copy", ConfigurationProxy<AConfiguration_copy>},
        {"AConfiguration_diff", ConfigurationProxy<GuestDiff>},
        {"AConfiguration_match", ConfigurationProxy<AConfiguration_match>},
        {"AConfiguration_getMcc", ConfigurationProxy<AConfiguration_getMcc>},
        {"AConfiguration_setMcc", ConfigurationProxy<AConfiguration_setMcc>},
        {"AConfiguration_getMnc", ConfigurationProxy<AConfiguration_getMnc>},
        {"AConfiguration_setMnc", ConfigurationProxy<AConfiguration_setMnc>},
        {"AConfiguration_getLanguage", ConfigurationProxy<AConfiguration_getLanguage>},
        {"AConfiguration_setLanguage", ConfigurationProxy<AConfiguration_setLanguage>},
        {"AConfiguration_getCountry", ConfigurationProxy<AConfiguration_getCountry>},
        {"AConfiguration_setCountry", ConfigurationProxy<AConfiguration_setCountry>},
        {"AConfiguration_getOrientation", ConfigurationProxy<AConfiguration_getOrientation>},
        {"AConfiguration_setOrientation", ConfigurationProxy<AConfiguration_setOrientation>},
        {"AConfiguration_getTouchscreen", ConfigurationProxy<AConfiguration_getTouchscreen>},
        {"AConfiguration_setTouchscreen", ConfigurationProxy<AConfiguration_setTouchscreen>},
        {"AConfiguration_getDensity", ConfigurationProxy<AConfiguration_getDensity>},
        {"AConfiguration_setDensity", ConfigurationProxy<AConfiguration_setDensity>},
        {"AConfiguration_getKeyboard", ConfigurationProxy<AConfiguration_getKeyboard>},
        {"AConfiguration_setKeyboard", ConfigurationProxy<AConfiguration_setKeyboard>},
        {"AConfiguration_getNavigation", ConfigurationProxy<AConfiguration_getNavigation>},
        {"AConfiguration_setNavigation", ConfigurationProxy<AConfiguration_setNavigation>},
        {"AConfiguration_getKeysHidden", ConfigurationProxy<AConfiguration_getKeysHidden>},
        {"AConfiguration_setKeysHidden", ConfigurationProxy<AConfiguration_setKeysHidden>},
        {"AConfiguration_getNavHidden", ConfigurationProxy<AConfiguration_getNavHidden>},
        {"AConfiguration_setNavHidden", ConfigurationProxy<AConfiguration_setNavHidden>},
        {"AConfiguration_getSdkVersion", ConfigurationProxy<AConfiguration_getSdkVersion>},
        {"AConfiguration_setSdkVersion", ConfigurationProxy<AConfiguration_setSdkVersion>},
        {"AConfiguration_getScreenSize", ConfigurationProxy<AConfiguration_getScreenSize>},
        {"AConfiguration_setScreenSize", ConfigurationProxy<AConfiguration_setScreenSize>},
        {"AConfiguration_getScreenLong", ConfigurationProxy<AConfiguration_getScreenLong>},
        {"AConfiguration_setScreenLong", ConfigurationProxy<AConfiguration_setScreenLong>},
        {"AConfiguration_getUiModeType", ConfigurationProxy<AConfiguration_getUiModeType>},
        {"AConfiguration_setUiModeType", ConfigurationProxy<AConfiguration_setUiModeType>},
        {"AConfiguration_getUiModeNight", ConfigurationProxy<AConfiguration_getUiModeNight>},
        {"AConfiguration_setUiModeNight", ConfigurationProxy<AConfiguration_setUiModeNight>},
        {"AConfiguration_getScreenWidthDp", ConfigurationProxy<AConfiguration_getScreenWidthDp>},
        {"AConfiguration_setScreenWidthDp", ConfigurationProxy<AConfiguration_setScreenWidthDp>},
        {"AConfiguration_getScreenHeightDp", ConfigurationProxy<AConfiguration_getScreenHeightDp>},
        {"AConfiguration_setScreenHeightDp", ConfigurationProxy<AConfiguration_setScreenHeightDp>},
        {"AConfiguration_getSmallestScreenWidthDp",
         ConfigurationProxy<AConfiguration_getSmallestScreenWidthDp>},
        {"AConfiguration_setSmallestScreenWidthDp",
         ConfigurationProxy<AConfiguration_setSmallestScreenWidthDp>},
        {"AConfiguration_getLayoutDirection",
         ConfigurationProxy<AConfiguration_getLayoutDirection>},
        {"AConfiguration_setLayoutDirection",
         ConfigurationProxy<AConfiguration_setLayoutDirection>},
    };
    for (const auto& [name, function] : kForwarded) {
        registry.Add(name, function);
    }

    // ---- window and activity ---------------------------------------------
    // An engine that renders below the panel's resolution asks the window for a
    // buffer geometry of its own and the platform composes the result scaled up.
    // Answering 0 without doing it left the engine believing it had resized its
    // framebuffer while the surface kept its laid-out size.
    registry.Add("ANativeWindow_setBuffersGeometry", [](HleCall& call) {
        void* window = LookupHostHandle(call.Arg(0));
        const WindowFunctions& functions = Windows();
        if (window == nullptr || functions.set_buffers_geometry == nullptr) {
            call.Return(0);
            return;
        }
        call.Return(static_cast<std::uint32_t>(functions.set_buffers_geometry(
            window, static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
            static_cast<int>(call.Arg(3)))));
    });
    // The only way a Java-based engine (Unity above all) turns the Surface the
    // framework handed it into the window EGL draws on. The guest calls it with
    // one of the bridge's object handles, so the host reference has to come back
    // out through the bridge first. Without this the engine gets a null window,
    // never creates an EGL surface and sits on an idle thread -- what looked
    // like a black screen with no error anywhere.
    registry.Add("ANativeWindow_fromSurface", [](HleCall& call) {
        using FromSurface = void* (*)(JNIEnv*, jobject);
        static const auto from_surface = [] {
            void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
            return library != nullptr
                       ? reinterpret_cast<FromSurface>(::dlsym(library, "ANativeWindow_fromSurface"))
                       : nullptr;
        }();
        JniBridge* bridge = CurrentJniBridge();
        JNIEnv* env = bridge != nullptr ? bridge->HostEnvironment() : nullptr;
        jobject surface = bridge != nullptr ? bridge->ResolveGuestObject(call.Arg(1)) : nullptr;
        void* window = (env != nullptr && surface != nullptr && from_surface != nullptr)
                           ? from_surface(env, surface)
                           : nullptr;
        // One host window is one handle: an engine that asks for the window of
        // the same surface twice must not grow the table. A handle holds one
        // reference, so the reference the platform just took for the repeated
        // call is given back here instead of being kept alive by the table.
        const std::uint32_t known = FindHostHandle(window);
        if (known != 0) {
            if (window != nullptr && Windows().release != nullptr) {
                Windows().release(window);
            }
            Log("ANativeWindow_fromSurface(handle=" + std::to_string(call.Arg(1)) +
                ") -> " + std::to_string(known) + " (same window)");
            call.Return(known);
            return;
        }
        const std::uint32_t handle = RegisterHostHandle(window);
        Log("ANativeWindow_fromSurface(handle=" + std::to_string(call.Arg(1)) + ") -> " +
            std::to_string(handle) + " host=" +
            std::to_string(reinterpret_cast<std::uintptr_t>(window)));
        call.Return(handle);
    });
    // The window outlives the guest's reference: it belongs to the view, and the
    // container keeps its own reference for as long as the guest's surface
    // exists. What the archive takes and gives back is counted here, so the
    // framework's window is not destroyed under a guest that still draws on it.
    registry.Add("ANativeWindow_acquire", [](HleCall& call) {
        void* window = LookupHostHandle(call.Arg(0));
        if (window == nullptr) {
            return;
        }
        {
            const std::lock_guard lock(g_window_lock);
            ++g_window_extra[call.Arg(0)];
        }
        if (Windows().acquire != nullptr) {
            Windows().acquire(window);
        }
    });
    registry.Add("ANativeWindow_release", [](HleCall& call) {
        void* window = LookupHostHandle(call.Arg(0));
        if (window == nullptr) {
            return;
        }
        bool taken = false;
        {
            const std::lock_guard lock(g_window_lock);
            const auto found = g_window_extra.find(call.Arg(0));
            if (found != g_window_extra.end() && found->second > 0) {
                --found->second;
                taken = true;
            }
        }
        if (taken && Windows().release != nullptr) {
            Windows().release(window);
        }
    });
    // The size of the window the framework handed over. An engine asks for it
    // before its first frame to size the framebuffer and the viewport; a zero
    // answer describes an empty surface.
    registry.Add("ANativeWindow_getWidth", [](HleCall& call) {
        call.Return(static_cast<std::uint32_t>(WindowExtent(call.Arg(0), false)));
    });
    registry.Add("ANativeWindow_getHeight", [](HleCall& call) {
        call.Return(static_cast<std::uint32_t>(WindowExtent(call.Arg(0), true)));
    });
    registry.Add("ANativeActivity_finish", [](HleCall&) { Log("guest requested finish"); });

    // Audio (OpenSL ES) has its own file: its objects need guest-side vtables,
    // which is a different kind of work from the flat calls above.
    RegisterOpenslesFunctions(registry);

    // ---- looper -----------------------------------------------------------
    registry.Add("ALooper_prepare", [](HleCall& call) {
        Looper* looper = PrepareThreadLooper(static_cast<std::int32_t>(call.Arg(0)));
        call.Return(looper != nullptr ? looper->handle : 0u);
    });
    registry.Add("ALooper_forThread", [](HleCall& call) {
        Looper* looper = AdoptHostLooper();
        call.Return(looper != nullptr ? looper->handle : 0u);
    });
    registry.Add("ALooper_acquire", [](HleCall& call) {
        Looper* looper = LooperForHandle(call.Arg(0));
        if (looper == nullptr || looper->host_looper == nullptr) {
            return;
        }
        {
            const std::lock_guard lock(g_host_looper_mutex);
            ++looper->guest_refs;
        }
        ::ALooper_acquire(looper->host_looper);
    });
    registry.Add("ALooper_release", [](HleCall& call) {
        Looper* looper = LooperForHandle(call.Arg(0));
        if (looper == nullptr || looper->host_looper == nullptr) {
            return;
        }
        {
            const std::lock_guard lock(g_host_looper_mutex);
            if (looper->guest_refs == 0) {
                return;
            }
            --looper->guest_refs;
        }
        ::ALooper_release(looper->host_looper);
    });
    registry.Add("ALooper_wake", [](HleCall& call) {
        Looper* looper = LooperForHandle(call.Arg(0));
        if (looper == nullptr || looper->host_looper == nullptr) {
            return;
        }
        ::ALooper_wake(looper->host_looper);
    });
    registry.Add("ALooper_addFd", [](HleCall& call) {
        Looper* looper = LooperForHandle(call.Arg(0));
        if (looper == nullptr) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        const LooperSource source{call.Arg(1), call.Arg(2), call.Arg(3), call.Arg(4),
                                  call.Arg(5)};
        if (!LooperAddSource(*looper, source)) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        ARMBAT_LOG_INFO("Armbat",
                            "looper: addFd fd=%d ident=%d events=0x%x callback=0x%08x data=0x%08x",
                            static_cast<int>(source.fd), static_cast<int>(source.ident),
                            static_cast<unsigned>(source.events), source.callback, source.data);
        call.Return(1);
    });
    registry.Add("ALooper_removeFd", [](HleCall& call) {
        Looper* looper = LooperForHandle(call.Arg(0));
        const bool removed = looper != nullptr && LooperRemoveSource(*looper, call.Arg(1));
        call.Return(removed ? 1u : static_cast<std::uint32_t>(-1));
    });
    registry.Add("ALooper_pollOnce", [](HleCall& call) {
        call.Return(static_cast<std::uint32_t>(
            PollLooperOnce(call, static_cast<std::int32_t>(call.Arg(0)))));
    });
    registry.Add("ALooper_pollAll", [](HleCall& call) {
        std::int32_t result = PollLooperOnce(call, static_cast<std::int32_t>(call.Arg(0)));
        while (result == kLooperCallback) {
            result = PollLooperOnce(call, 0);
        }
        call.Return(static_cast<std::uint32_t>(result));
    });

    // ---- input ------------------------------------------------------------
    //
    // The container feeds the queue from the host's touch stream
    // (GuestNatives.touch); the archive drains it from its own loop. The wake
    // pipe is what makes ALooper_pollAll return LOOPER_ID_INPUT the way a
    // device's input queue does -- without it the loop sleeps through touches.
    registry.Add("AInputQueue_attachLooper", [](HleCall& call) {
        const int fd = GuestInputQueue::Instance().Attach();
        if (fd < 0) {
            return;
        }
        // The queue goes on the looper the caller names, exactly as on a device.
        Looper* looper = ResolveThreadLooper(call.Arg(1));
        if (looper == nullptr) {
            return;
        }
        // A queue has one consumer: the platform attaches it to one looper, and
        // a later attach moves it instead of leaving two readers behind. Two
        // readers split one gesture between them -- one takes the down, the
        // other the move -- and an archive waiting for the rest of that gesture
        // then waits for a touch that was already delivered to somebody else.
        const LooperSource source{static_cast<std::uint32_t>(fd), call.Arg(2),
                                  static_cast<std::uint32_t>(POLLIN), call.Arg(3), call.Arg(4)};
        {
            const std::lock_guard lock(Loopers().mutex);
            for (auto& entry : Loopers().by_handle) {
                if (entry.second.get() != looper) {
                    LooperRemoveSource(*entry.second, static_cast<std::uint32_t>(fd));
                }
            }
            LooperAddSource(*looper, source);
        }
        ARMBAT_LOG_INFO("Armbat",
                            "input: attachLooper looper=%u ident=%d callback=0x%08x data=0x%08x",
                            static_cast<unsigned>(looper->handle),
                            static_cast<int>(source.ident), source.callback, source.data);
    });
    registry.Add("AInputQueue_detachLooper", [](HleCall&) {
        const int fd = GuestInputQueue::Instance().ReadFd();
        if (fd < 0) {
            return;
        }
        {
            // One queue, one owner: the descriptor leaves every looper it was
            // attached to, so a re-attach cannot leave a stale reader behind.
            LooperTable& table = Loopers();
            const std::lock_guard lock(table.mutex);
            for (auto& entry : table.by_handle) {
                LooperRemoveSource(*entry.second, static_cast<std::uint32_t>(fd));
            }
        }
        GuestInputQueue::Instance().Detach(fd);
    });
    registry.Add("AInputQueue_getEvent", [&registry](HleCall& call) {
        InputEvent event;
        if (!GuestInputQueue::Instance().Pop(&event)) {
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        const std::uint32_t address = StoreInputEvent(registry, event);
        if (address == 0 || !call.CopyOut(call.Arg(1), &address, sizeof(address))) {
            ReleaseInputEvent(address);
            call.Return(static_cast<std::uint32_t>(-1));
            return;
        }
        call.Return(0);
    });
    // The IME lives in the host and never sees a guest event, so nothing is
    // dispatched for it: the archive handles every event itself.
    registry.Add("AInputQueue_preDispatchEvent", [](HleCall& call) { call.Return(0); });
    registry.Add("AInputQueue_finishEvent", [](HleCall& call) {
        ReleaseInputEvent(call.Arg(1));
    });

    registry.Add("AInputEvent_getType", [](HleCall& call) {
        const GuestInputEvent* event = InputEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->type) : 0u);
    });
    registry.Add("AInputEvent_getSource", [](HleCall& call) {
        const GuestInputEvent* event = InputEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->source) : 0u);
    });
    registry.Add("AInputEvent_getDeviceId", [](HleCall& call) {
        const GuestInputEvent* event = InputEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->device_id) : 0u);
    });
    registry.Add("AMotionEvent_getAction", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->action) : 0u);
    });
    registry.Add("AMotionEvent_getPointerCount", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->pointer_count) : 0u);
    });
    registry.Add("AMotionEvent_getPointerId", [](HleCall& call) {
        const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), call.Arg(1));
        call.Return(pointer != nullptr ? static_cast<std::uint32_t>(pointer->id) : 0u);
    });
    const auto add_motion_float = [&registry](const char* name,
                                              float GuestInputPointer::*field) {
        registry.Add(name, [field](HleCall& call) {
            const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), call.Arg(1));
            ReturnFloat(call, pointer != nullptr ? pointer->*field : 0.0f);
        });
    };
    add_motion_float("AMotionEvent_getX", &GuestInputPointer::x);
    add_motion_float("AMotionEvent_getY", &GuestInputPointer::y);
    add_motion_float("AMotionEvent_getRawX", &GuestInputPointer::raw_x);
    add_motion_float("AMotionEvent_getRawY", &GuestInputPointer::raw_y);
    add_motion_float("AMotionEvent_getPressure", &GuestInputPointer::pressure);
    add_motion_float("AMotionEvent_getSize", &GuestInputPointer::size);
    add_motion_float("AMotionEvent_getTouchMajor", &GuestInputPointer::touch_major);
    add_motion_float("AMotionEvent_getTouchMinor", &GuestInputPointer::touch_minor);
    add_motion_float("AMotionEvent_getToolMajor", &GuestInputPointer::touch_major);
    add_motion_float("AMotionEvent_getToolMinor", &GuestInputPointer::touch_minor);
    registry.Add("AMotionEvent_getToolType", [](HleCall& call) {
        const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), call.Arg(1));
        call.Return(pointer != nullptr ? static_cast<std::uint32_t>(pointer->tool_type) : 0u);
    });
    // The container queues complete events: the host's historical samples are
    // already part of the move stream, so no event carries history of its own.
    registry.Add("AMotionEvent_getHistorySize", [](HleCall& call) { call.Return(0); });
    // Nanoseconds since boot, which is what the platform answers. The host's
    // events carry milliseconds, and a zero here made every frame look
    // simultaneous to a game that measures the time between two events.
    const auto add_motion_time = [](std::int64_t GuestInputEvent::*field) {
        return [field](HleCall& call) {
            const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
            const std::int64_t nanos = event != nullptr ? event->*field * 1000000 : 0;
            call.ReturnPair(static_cast<std::uint32_t>(nanos & 0xffffffffu),
                            static_cast<std::uint32_t>(nanos >> 32));
        };
    };
    registry.Add("AMotionEvent_getEventTime",
                 add_motion_time(&GuestInputEvent::event_time));
    registry.Add("AMotionEvent_getDownTime",
                 add_motion_time(&GuestInputEvent::down_time));
    // The platform keeps a short history of samples inside one move event; this
    // container queues one sample per event, so the history size is zero. An
    // archive that asks for a historical sample anyway (index 0 is the one a
    // batch-less stream implies) must get the sample the event carries, not a
    // zero: a zero coordinate puts the touch in the corner of the screen and
    // every hit test misses.
    const auto add_historical_float = [&registry](const char* name,
                                                  float GuestInputPointer::*field) {
        registry.Add(name, [field](HleCall& call) {
            const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), call.Arg(1));
            ReturnFloat(call, pointer != nullptr ? pointer->*field : 0.0f);
        });
    };
    add_historical_float("AMotionEvent_getHistoricalX", &GuestInputPointer::x);
    add_historical_float("AMotionEvent_getHistoricalY", &GuestInputPointer::y);
    add_historical_float("AMotionEvent_getHistoricalRawX", &GuestInputPointer::raw_x);
    add_historical_float("AMotionEvent_getHistoricalRawY", &GuestInputPointer::raw_y);
    add_historical_float("AMotionEvent_getHistoricalPressure", &GuestInputPointer::pressure);
    add_historical_float("AMotionEvent_getHistoricalSize", &GuestInputPointer::size);
    registry.Add("AMotionEvent_getHistoricalEventTime",
                 add_motion_time(&GuestInputEvent::event_time));
    registry.Add("AMotionEvent_getMetaState", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->meta_state) : 0u);
    });
    registry.Add("AMotionEvent_getFlags", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->flags) : 0u);
    });
    registry.Add("AMotionEvent_getEdgeFlags", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->edge_flags) : 0u);
    });
    // The action index is the high byte of the packed action; an event that
    // names no pointer answers index 0, as the platform does.
    registry.Add("AMotionEvent_getActionIndex", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        call.Return(event != nullptr
                        ? static_cast<std::uint32_t>((event->action >> 8) & 0xff)
                        : 0u);
    });
    registry.Add("AMotionEvent_findPointerIndex", [](HleCall& call) {
        const GuestInputEvent* event = MotionEventAt(call, call.Arg(0));
        const auto wanted = static_cast<std::int32_t>(call.Arg(1));
        if (event != nullptr) {
            for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(event->pointer_count);
                 ++index) {
                const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), index);
                if (pointer != nullptr && pointer->id == wanted) {
                    call.Return(index);
                    return;
                }
            }
        }
        call.Return(static_cast<std::uint32_t>(-1));
    });
    // The guest's window covers the whole virtual screen, so no event is ever
    // offset from it; only the precision is the identity of the units.
    for (const char* name : {"AMotionEvent_getXOffset", "AMotionEvent_getYOffset"}) {
        registry.Add(name, [](HleCall& call) { ReturnFloat(call, 0.0f); });
    }
    for (const char* name : {"AMotionEvent_getXPrecision", "AMotionEvent_getYPrecision"}) {
        registry.Add(name, [](HleCall& call) { ReturnFloat(call, 1.0f); });
    }
    // AMOTION_EVENT_ORIENTATION_0: the touch surface is upright, which is what
    // the guest's virtual screen is, whatever the device's rotation.
    registry.Add("AMotionEvent_getOrientation", [](HleCall& call) { call.Return(0); });
    registry.Add("AMotionEvent_getAxisValue", [](HleCall& call) {
        const GuestInputPointer* pointer = InputPointerAt(call, call.Arg(0), call.Arg(2));
        if (pointer == nullptr) {
            ReturnFloat(call, 0.0f);
            return;
        }
        float value = 0.0f;
        switch (static_cast<int>(call.Arg(1))) {
            case 0: value = pointer->x; break;            // AMOTION_EVENT_AXIS_X
            case 1: value = pointer->y; break;            // AMOTION_EVENT_AXIS_Y
            case 2: value = pointer->pressure; break;     // AMOTION_EVENT_AXIS_PRESSURE
            case 3: value = pointer->size; break;         // AMOTION_EVENT_AXIS_SIZE
            case 4: value = pointer->touch_major; break;  // AMOTION_EVENT_AXIS_TOUCH_MAJOR
            case 5: value = pointer->touch_minor; break;  // AMOTION_EVENT_AXIS_TOUCH_MINOR
            case 6: value = pointer->touch_major; break;  // AMOTION_EVENT_AXIS_TOOL_MAJOR
            case 7: value = pointer->touch_minor; break;  // AMOTION_EVENT_AXIS_TOOL_MINOR
            default: break;
        }
        ReturnFloat(call, value);
    });
    registry.Add("AKeyEvent_getAction", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->action) : 0u);
    });
    registry.Add("AKeyEvent_getKeyCode", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->key_code) : 0u);
    });
    registry.Add("AKeyEvent_getMetaState", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->meta_state) : 0u);
    });
    registry.Add("AKeyEvent_getRepeatCount", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->repeat_count) : 0u);
    });
    registry.Add("AKeyEvent_getFlags", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->flags) : 0u);
    });
    registry.Add("AKeyEvent_getScanCode", [](HleCall& call) {
        const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
        call.Return(event != nullptr ? static_cast<std::uint32_t>(event->scan_code) : 0u);
    });
    // A key carries its times the way a touch does: the platform answers
    // nanoseconds since boot and the queued event holds milliseconds.
    const auto add_key_time = [](std::int64_t GuestInputEvent::*field) {
        return [field](HleCall& call) {
            const GuestInputEvent* event = KeyEventAt(call, call.Arg(0));
            const std::int64_t nanos = event != nullptr ? event->*field * 1000000 : 0;
            call.ReturnPair(static_cast<std::uint32_t>(nanos & 0xffffffffu),
                            static_cast<std::uint32_t>(nanos >> 32));
        };
    };
    registry.Add("AKeyEvent_getEventTime", add_key_time(&GuestInputEvent::event_time));
    registry.Add("AKeyEvent_getDownTime", add_key_time(&GuestInputEvent::down_time));

    // ---- EGL --------------------------------------------------------------
    //
    // EGL objects are host pointers but only 32 bits wide in the guest, so every
    // display, config, context and surface crosses the boundary through the
    // shared handle table. Attribute lists are int arrays and are copied.
    registry.Add("eglGetDisplay", [](HleCall& call) {
        using Function = void* (*)(void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetDisplay"));
        void* display =
            function != nullptr
                ? function(reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(0))))
                : nullptr;
        const std::uint32_t handle = RegisterHostHandle(display);
        Log("eglGetDisplay(" + std::to_string(call.Arg(0)) + ") -> handle " +
            std::to_string(handle) + " host " + std::to_string(reinterpret_cast<std::uintptr_t>(display)));
        call.Return(handle);
    });
    registry.Add("eglInitialize", [](HleCall& call) {
        using Function = int (*)(void*, int*, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglInitialize"));
        void* display = LookupHostHandle(call.Arg(0));
        int major = 0;
        int minor = 0;
        const int result =
            (function != nullptr && display != nullptr) ? function(display, &major, &minor) : 0;
        if (call.Arg(1) != 0) {
            call.CopyOut(call.Arg(1), &major, sizeof(major));
        }
        if (call.Arg(2) != 0) {
            call.CopyOut(call.Arg(2), &minor, sizeof(minor));
        }
        Log("eglInitialize(display=" + std::to_string(call.Arg(0)) + ") -> " +
            std::to_string(result) + " " + std::to_string(major) + "." + std::to_string(minor));
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglChooseConfig", [](HleCall& call) {
        using Function = int (*)(void*, const int*, void**, int, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglChooseConfig"));
        void* display = LookupHostHandle(call.Arg(0));
        const std::vector<std::int32_t> attribs = ReadInts(call, call.Arg(1), 64);
        const int count = static_cast<int>(call.Arg(3));
        // Ask for a full page of configs even when the caller only wants the
        // count (config_size == 0); some implementations report zero matches
        // when the output array is too small to hold them.
        const int capacity = std::max(count, 64);
        std::vector<void*> configs(static_cast<std::size_t>(capacity), nullptr);
        int found = 0;
        const int result =
            (function != nullptr && display != nullptr)
                ? function(display, attribs.data(), configs.data(), capacity, &found)
                : 0;
        if (result != 0 && call.Arg(2) != 0 && count > 0) {
            const int produced = std::min(found, count);
            std::vector<std::uint32_t> handles(static_cast<std::size_t>(produced), 0);
            for (int i = 0; i < produced; ++i) {
                handles[static_cast<std::size_t>(i)] =
                    RegisterHostHandle(configs[static_cast<std::size_t>(i)]);
            }
            call.CopyOut(call.Arg(2), handles.data(), handles.size() * sizeof(std::uint32_t));
        }
        if (call.Arg(4) != 0) {
            call.CopyOut(call.Arg(4), &found, sizeof(found));
        }
        std::string line = "eglChooseConfig(display=" + std::to_string(call.Arg(0)) + " count=" +
                           std::to_string(count) + ") -> " + std::to_string(result) + " found=" +
                           std::to_string(found) + " err=";
        {
            using GetError = int (*)(void);
            const auto get_error = reinterpret_cast<GetError>(EglSymbol("eglGetError"));
            line += std::to_string(get_error != nullptr ? get_error() : -1);
        }
        line += " attribs:";
        for (const std::int32_t value : attribs) {
            line += " " + std::to_string(value);
        }
        Log(line);
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglGetConfigs", [](HleCall& call) {
        using Function = int (*)(void*, void**, int, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetConfigs"));
        void* display = LookupHostHandle(call.Arg(0));
        const std::uint32_t list = call.Arg(1);
        const int size = static_cast<int>(call.Arg(2));
        const std::uint32_t num_config = call.Arg(3);
        const std::size_t slots = static_cast<std::size_t>(std::max(size, 0));
        const bool valid =
            num_config != 0 && call.Mapped(num_config, sizeof(std::int32_t)) != nullptr &&
            (list == 0 || call.Mapped(list, slots * sizeof(std::uint32_t)) != nullptr);
        int found = 0;
        int result = 0;
        if (function != nullptr && valid) {
            // One spare slot, as a null list would ask the host for the total.
            std::vector<void*> configs(slots + 1, nullptr);
            result = function(display, list != 0 ? configs.data() : nullptr, size, &found);
            found = result != 0 ? found : 0;
            for (int i = 0; list != 0 && i < std::min(found, size); ++i) {
                const std::uint32_t handle =
                    RegisterHostHandle(configs[static_cast<std::size_t>(i)]);
                call.CopyOut(list + static_cast<std::uint32_t>(i) * sizeof(handle), &handle,
                             sizeof(handle));
            }
        } else if (function != nullptr) {
            // Leaves EGL_BAD_PARAMETER behind for the guest's eglGetError.
            function(display, nullptr, 0, nullptr);
        }
        if (num_config != 0) {
            call.CopyOut(num_config, &found, sizeof(found));
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglGetConfigAttrib", [](HleCall& call) {
        using Function = int (*)(void*, void*, int, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetConfigAttrib"));
        void* config = LookupHostHandle(call.Arg(1));
        int value = 0;
        const int result =
            (function != nullptr && config != nullptr)
                ? function(LookupHostHandle(call.Arg(0)), config, static_cast<int>(call.Arg(2)),
                           &value)
                : 0;
        if (call.Arg(3) != 0) {
            call.CopyOut(call.Arg(3), &value, sizeof(value));
        }
        Log("eglGetConfigAttrib(config=" + std::to_string(call.Arg(1)) + " attr=" +
            std::to_string(call.Arg(2)) + ") -> " + std::to_string(result) + " value=" +
            std::to_string(value));
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglCreateContext", [](HleCall& call) {
        using Function = void* (*)(void*, void*, void*, const int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglCreateContext"));
        std::vector<std::int32_t> attribs = ReadInts(call, call.Arg(3), 64);
        // The container forwards GLES 2.0 only: ask for a 2.0 context even when
        // the guest would prefer a newer one, so the driver never hands back a
        // context whose ES3 entry points we cannot serve.
        // The version that is actually requested is remembered too: an ES 1.x
        // context has no shaders and no framebuffer objects, and the pixel pass
        // must never touch it (its ES 2.0 entry points are empty slots and the
        // call jumps through null).
        int client_version = 1;
        for (std::size_t i = 0; i + 1 < attribs.size(); i += 2) {
            if (attribs[i] == 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */) {
                if (attribs[i + 1] > 2) {
                    attribs[i + 1] = 2;
                }
                if (attribs[i + 1] > client_version) {
                    client_version = attribs[i + 1];
                }
            }
        }
        std::string attrib_text;
        for (const std::int32_t value : attribs) {
            attrib_text += " " + std::to_string(value);
        }
        void* context = function != nullptr
                            ? function(LookupHostHandle(call.Arg(0)),
                                       LookupHostHandle(call.Arg(1)),
                                       LookupHostHandle(call.Arg(2)), attribs.data())
                            : nullptr;
        const std::uint32_t handle = RegisterHostHandle(context);
        if (context != nullptr) {
            image::ContextCreated(context, client_version);
        }
        Log("eglCreateContext(display=" + std::to_string(call.Arg(0)) + " config=" +
            std::to_string(call.Arg(1)) + " share=" + std::to_string(call.Arg(2)) +
            ") -> " + std::to_string(handle) + " attribs:" + attrib_text);
        call.Return(handle);
    });
    registry.Add("eglCreateWindowSurface", [](HleCall& call) {
        using Function = void* (*)(void*, void*, void*, const int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglCreateWindowSurface"));
        const std::vector<std::int32_t> attribs = ReadInts(call, call.Arg(3), 64);
        // The third argument is the guest's ANativeWindow handle, not the host
        // window pointer: the container registered that pointer when the
        // framework created the surface.
        void* display = LookupHostHandle(call.Arg(0));
        void* config = LookupHostHandle(call.Arg(1));
        void* surface = function != nullptr
                            ? function(display, config, LookupHostHandle(call.Arg(2)),
                                       attribs.data())
                            : nullptr;
        const std::uint32_t handle = RegisterHostHandle(surface);
        // The offscreen frame the container may interpose takes the depth and
        // stencil this configuration promises, so it is told before the guest
        // can draw into the surface.
        image::SurfaceCreated(display, config, surface);
        Log("eglCreateWindowSurface(display=" + std::to_string(call.Arg(0)) + " config=" +
            std::to_string(call.Arg(1)) + " window=" + std::to_string(call.Arg(2)) + ") -> " +
            std::to_string(handle));
        call.Return(handle);
    });
    registry.Add("eglCreatePbufferSurface", [](HleCall& call) {
        using Function = void* (*)(void*, void*, const int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglCreatePbufferSurface"));
        const std::vector<std::int32_t> attribs = ReadInts(call, call.Arg(2), 64);
        void* surface = function != nullptr
                            ? function(LookupHostHandle(call.Arg(0)),
                                       LookupHostHandle(call.Arg(1)), attribs.data())
                            : nullptr;
        call.Return(RegisterHostHandle(surface));
    });
    registry.Add("eglMakeCurrent", [](HleCall& call) {
        using Function = int (*)(void*, void*, void*, void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglMakeCurrent"));
        void* display = LookupHostHandle(call.Arg(0));
        // eglMakeCurrent(display, draw, read, context).
        void* draw = LookupHostHandle(call.Arg(1));
        void* context = LookupHostHandle(call.Arg(3));
        const int result =
            function != nullptr ? function(display, draw, LookupHostHandle(call.Arg(2)), context)
                                : 0;
        if (result != 0) {
            // The offscreen frame only stands in for a surface that is really
            // being drawn and presented; anything else (a pbuffer, no surface)
            // stays the guest's own business. The context decides whether the
            // pass may touch GL at all.
            image::CurrentSurface(draw);
            image::CurrentContext(context);
        }
        Log("eglMakeCurrent(display=" + std::to_string(call.Arg(0)) + " draw=" +
            std::to_string(call.Arg(1)) + " read=" + std::to_string(call.Arg(2)) + " context=" +
            std::to_string(call.Arg(3)) + ") -> " + std::to_string(result));
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglSwapBuffers", [](HleCall& call) {
        using Function = int (*)(void*, void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglSwapBuffers"));
        void* display = LookupHostHandle(call.Arg(0));
        void* surface = LookupHostHandle(call.Arg(1));
        // The frame is finished: what the guest drew into the offscreen target
        // is sharpened into the real backbuffer now, before it is handed over.
        image::Present(display, surface);
        frame::ProbeFrame("native");
        const int result = function != nullptr ? function(display, surface) : 0;
        if (result != 0) {
            perf::RecordFrame();
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglSwapInterval", [](HleCall& call) {
        using Function = int (*)(void*, int);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglSwapInterval"));
        const int result = function != nullptr
                               ? function(LookupHostHandle(call.Arg(0)),
                                          static_cast<int>(call.Arg(1)))
                               : 0;
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglDestroyContext", [](HleCall& call) {
        using Function = int (*)(void*, void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglDestroyContext"));
        void* context = LookupHostHandle(call.Arg(1));
        const int result =
            function != nullptr ? function(LookupHostHandle(call.Arg(0)), context) : 0;
        if (result != 0) {
            // The offscreen frame and the pass lived in that context.
            image::ContextDestroyed(context);
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglDestroySurface", [](HleCall& call) {
        using Function = int (*)(void*, void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglDestroySurface"));
        void* surface = LookupHostHandle(call.Arg(1));
        const int result =
            function != nullptr ? function(LookupHostHandle(call.Arg(0)), surface) : 0;
        image::SurfaceDestroyed(surface);
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglTerminate", [](HleCall& call) {
        using Function = int (*)(void*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglTerminate"));
        const int result =
            function != nullptr ? function(LookupHostHandle(call.Arg(0))) : 0;
        if (result != 0) {
            image::Forget();
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglGetError", [](HleCall& call) {
        using Function = int (*)(void);
        const unsigned int held = frame::TakeEglError();
        if (held != 0) {
            call.Return(held);
            return;
        }
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetError"));
        call.Return(static_cast<std::uint32_t>(function != nullptr ? function() : 0));
    });
    registry.Add("eglQuerySurface", [](HleCall& call) {
        using Function = int (*)(void*, void*, int, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglQuerySurface"));
        int value = 0;
        const int result = function != nullptr
                               ? function(LookupHostHandle(call.Arg(0)),
                                          LookupHostHandle(call.Arg(1)),
                                          static_cast<int>(call.Arg(2)), &value)
                               : 0;
        if (call.Arg(3) != 0) {
            call.CopyOut(call.Arg(3), &value, sizeof(value));
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    // An engine asks for the context version right after making it current and
    // decides from the answer whether its shader path can run at all. A missing
    // handler answers EGL_FALSE and writes nothing, the engine tears the surface
    // down and carries on with a renderer that was never activated -- the next
    // createSprite() then returns null and the caller stores into it.
    registry.Add("eglQueryContext", [](HleCall& call) {
        using Function = int (*)(void*, void*, int, int*);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglQueryContext"));
        int value = 0;
        const int result = function != nullptr
                               ? function(LookupHostHandle(call.Arg(0)),
                                          LookupHostHandle(call.Arg(1)),
                                          static_cast<int>(call.Arg(2)), &value)
                               : 0;
        // The container asks for a 2.0 context. Where the driver answers with an
        // ES 3.x one, say so: Skylanders Trap Team only activates its renderer
        // on 3. A context that really is 2.0 keeps the driver's answer.
        constexpr int kEglContextClientVersion = 0x3098;
        if (result != 0 && value == 2 &&
            static_cast<int>(call.Arg(2)) == kEglContextClientVersion) {
            const auto current =
                reinterpret_cast<void* (*)(void)>(EglSymbol("eglGetCurrentContext"));
            if (current != nullptr && current() == LookupHostHandle(call.Arg(1)) &&
                CurrentContextIsEs3()) {
                value = 3;
            }
        }
        if (call.Arg(3) != 0) {
            call.CopyOut(call.Arg(3), &value, sizeof(value));
        }
        call.Return(static_cast<std::uint32_t>(result));
    });
    registry.Add("eglGetCurrentContext", [](HleCall& call) {
        using Function = void* (*)(void);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetCurrentContext"));
        call.Return(RegisterHostHandle(function != nullptr ? function() : nullptr));
    });
    registry.Add("eglGetCurrentSurface", [](HleCall& call) {
        using Function = void* (*)(int);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetCurrentSurface"));
        call.Return(RegisterHostHandle(
            function != nullptr ? function(static_cast<int>(call.Arg(0))) : nullptr));
    });
    registry.Add("eglGetCurrentDisplay", [](HleCall& call) {
        using Function = void* (*)(void);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglGetCurrentDisplay"));
        call.Return(RegisterHostHandle(function != nullptr ? function() : nullptr));
    });
    for (const char* name : {"eglReleaseThread", "eglWaitClient", "eglWaitGL", "eglWaitNative"}) {
        registry.Add(name, [](HleCall& call) { call.Return(1); });
    }
    registry.Add("eglBindAPI", [](HleCall& call) { call.Return(1); });
    registry.Add("eglQueryAPI", [](HleCall& call) { call.Return(0x30a0u); });  // EGL_OPENGL_ES_API
    registry.Add("eglQueryString", [&registry](HleCall& call) {
        using Function = const char* (*)(void*, int);
        const auto function = reinterpret_cast<Function>(EglSymbol("eglQueryString"));
        if (function == nullptr) {
            call.Return(0);
            return;
        }
        const int attribute = static_cast<int>(call.Arg(1));
        const char* text = function(LookupHostHandle(call.Arg(0)), attribute);
        if (text == nullptr) {
            call.Return(0);
            return;
        }
        // The string lives in the host library, so it has to be copied where the
        // guest can reach it. Keep one cell per attribute: callers do hold on to
        // EGL_EXTENSIONS and the like.
        struct CachedString {
            std::uint32_t cell = 0;
            std::string text;
        };
        static std::unordered_map<int, CachedString> cache;
        CachedString& entry = cache[attribute];
        const std::size_t length = std::strlen(text);
        if (entry.cell == 0 || entry.text != std::string(text, length)) {
            if (entry.cell != 0) {
                registry.ReleaseData(entry.cell);
            }
            entry.text.assign(text, length);
            entry.cell = registry.AllocateData(static_cast<std::uint32_t>(length + 1));
            if (entry.cell == 0) {
                call.Return(0);
                return;
            }
            call.CopyOut(entry.cell, entry.text.c_str(), entry.text.size() + 1);
        }
        Log("eglQueryString(attr=" + std::to_string(attribute) + "): " +
            entry.text.substr(0, 120));
        call.Return(entry.cell);
    });
    registry.Add("eglGetProcAddress", [&registry](HleCall& call) {
        std::string name;
        if (!call.ReadCString(call.Arg(0), name, 256)) {
            call.Return(0);
            return;
        }
        const std::uint32_t address = registry.Resolve(name);
        // A null here is a function the guest then cannot call, and the only
        // other trace of it is the silence that follows.
        static std::mutex seen_mutex;
        static std::set<std::string> seen;
        bool first = false;
        {
            const std::lock_guard lock(seen_mutex);
            first = seen.size() < 200 && seen.insert(name).second;
        }
        if (first) {
            Log("eglGetProcAddress(" + name + ") -> " +
                (address != 0 ? std::to_string(address) : std::string("null")));
        }
        call.Return(address);
    });

    // ---- bitmap -----------------------------------------------------------
    //
    // libjnigraphics: the Java bitmap a game decodes with BitmapFactory is
    // copied into a guest buffer, and until this existed every texture went
    // through a call that returned zero and left the caller's struct untouched.
    // Corona then read a garbage pixel format, dropped the image, and finally
    // dereferenced the null lockPixels cell and took the process down.
    registry.Add("AndroidBitmap_getInfo", [](HleCall& call) {
        JniBridge* bridge = CurrentJniBridge();
        JNIEnv* env = bridge != nullptr ? bridge->HostEnvironment() : nullptr;
        jobject bitmap = bridge != nullptr ? bridge->ResolveGuestObject(call.Arg(1)) : nullptr;
        if (env == nullptr || bitmap == nullptr || call.Arg(2) == 0) {
            call.Return(kBitmapBadParameter);
            return;
        }
        BitmapInfo info;
        if (!ReadBitmapInfo(env, bitmap, &info)) {
            call.Return(kBitmapJniException);
            return;
        }
        // AndroidBitmapInfo: width, height, stride, format, flags. The flags
        // word has been part of the struct for as long as any caller of this
        // API has been built, and a guest that only knows four fields reads the
        // same three after the header either way.
        const std::uint32_t fields[5] = {info.width, info.height, info.stride,
                                         info.format, 0};
        if (!call.CopyOut(call.Arg(2), fields, sizeof(fields))) {
            call.Return(kBitmapBadParameter);
            return;
        }
        call.Return(0);
    });
    registry.Add("AndroidBitmap_lockPixels", [&registry](HleCall& call) {
        JniBridge* bridge = CurrentJniBridge();
        JNIEnv* env = bridge != nullptr ? bridge->HostEnvironment() : nullptr;
        jobject bitmap = bridge != nullptr ? bridge->ResolveGuestObject(call.Arg(1)) : nullptr;
        if (env == nullptr || bitmap == nullptr || g_heap == nullptr ||
            call.Mapped(call.Arg(2), sizeof(std::uint32_t)) == nullptr) {
            call.Return(kBitmapBadParameter);
            return;
        }
        BitmapInfo info;
        if (!ReadBitmapInfo(env, bitmap, &info)) {
            call.Return(kBitmapJniException);
            return;
        }
        const std::uint64_t bytes = static_cast<std::uint64_t>(info.stride) * info.height;
        if (bytes == 0 || bytes > 0x7FFFFFFFu) {
            call.Return(kBitmapAllocationFailed);
            return;
        }
        const std::uint32_t address = g_heap->Allocate(static_cast<std::uint32_t>(bytes));
        if (address == 0) {
            call.Return(kBitmapAllocationFailed);
            return;
        }

        jclass bitmap_class = env->GetObjectClass(bitmap);
        const jmethodID copy_in =
            bitmap_class != nullptr
                ? env->GetMethodID(bitmap_class, "copyPixelsToBuffer", "(Ljava/nio/Buffer;)V")
                : nullptr;
        if (copy_in == nullptr) {
            env->ExceptionClear();
            if (bitmap_class != nullptr) {
                env->DeleteLocalRef(bitmap_class);
            }
            g_heap->Release(address);
            call.Return(kBitmapJniException);
            return;
        }
        // A direct buffer is a view of the arena, not a copy: the platform writes
        // the bitmap's rows straight into the memory the guest will read.
        jobject buffer = env->NewDirectByteBuffer(registry.Arena().Ptr(address),
                                                  static_cast<jlong>(bytes));
        if (buffer != nullptr) {
            env->CallVoidMethod(bitmap, copy_in, buffer);
            env->DeleteLocalRef(buffer);
        }
        env->DeleteLocalRef(bitmap_class);
        if (buffer == nullptr || env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
            g_heap->Release(address);
            call.Return(kBitmapJniException);
            return;
        }

        // The lock outlives the call, so the object behind it has to as well: the
        // bridge's handle is released with the call that carried it.
        jobject kept = env->NewGlobalRef(bitmap);
        if (kept == nullptr) {
            g_heap->Release(address);
            call.Return(kBitmapAllocationFailed);
            return;
        }
        {
            const std::lock_guard lock(g_bitmap_mutex);
            g_bitmap_locks.push_back(
                {address, static_cast<std::uint32_t>(bytes), kept});
        }
        call.CopyOut(call.Arg(2), &address, sizeof(address));
        call.Return(0);
    });
    registry.Add("AndroidBitmap_unlockPixels", [&registry](HleCall& call) {
        JniBridge* bridge = CurrentJniBridge();
        JNIEnv* env = bridge != nullptr ? bridge->HostEnvironment() : nullptr;
        jobject bitmap = bridge != nullptr ? bridge->ResolveGuestObject(call.Arg(1)) : nullptr;
        if (env == nullptr || bitmap == nullptr) {
            call.Return(kBitmapBadParameter);
            return;
        }
        BitmapLock entry;
        {
            const std::lock_guard lock(g_bitmap_mutex);
            const std::size_t index = FindBitmapLock(env, bitmap);
            if (index >= g_bitmap_locks.size()) {
                call.Return(0);
                return;
            }
            entry = g_bitmap_locks[index];
            g_bitmap_locks.erase(g_bitmap_locks.begin() + static_cast<std::ptrdiff_t>(index));
        }

        // A mutable bitmap may have been edited through the buffer; an immutable
        // one rejects the copy back, so it is only asked for when it can accept
        // one. Corona's texture path only reads, and its bitmaps are immutable.
        jclass bitmap_class = env->GetObjectClass(bitmap);
        const jmethodID is_mutable =
            bitmap_class != nullptr ? env->GetMethodID(bitmap_class, "isMutable", "()Z") : nullptr;
        if (is_mutable != nullptr && env->CallBooleanMethod(bitmap, is_mutable) != JNI_FALSE) {
            const jmethodID copy_back = env->GetMethodID(bitmap_class, "copyPixelsFromBuffer",
                                                         "(Ljava/nio/Buffer;)V");
            if (copy_back != nullptr) {
                jobject buffer = env->NewDirectByteBuffer(registry.Arena().Ptr(entry.address),
                                                          static_cast<jlong>(entry.bytes));
                if (buffer != nullptr) {
                    env->CallVoidMethod(bitmap, copy_back, buffer);
                    env->DeleteLocalRef(buffer);
                }
            }
        }
        if (bitmap_class != nullptr) {
            env->DeleteLocalRef(bitmap_class);
        }
        // Any exception here belongs to the container's own copy, not to the
        // guest's call: the lock is released either way.
        if (env->ExceptionCheck() != JNI_FALSE) {
            env->ExceptionClear();
        }
        if (entry.bitmap != nullptr) {
            env->DeleteGlobalRef(entry.bitmap);
        }
        if (g_heap != nullptr) {
            g_heap->Release(entry.address);
        }
        call.Return(0);
    });

    RegisterGlesFunctions(registry);

    // Sensors run on the host's own implementation, behind a pump thread; see
    // guest_sensors.cpp.
    RegisterSensorFunctions(registry);
}

}  // namespace armbat
