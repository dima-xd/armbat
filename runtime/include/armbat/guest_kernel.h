#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fcntl.h>

#include <sys/stat.h>

#include "armbat/guest_memory.h"
#include "armbat/read_window.h"

namespace armbat {

class A32Machine;
class GuestArena;

// Address ranges the kernel hands out. The defaults fit the 4 GiB runtime arena;
// the selftest uses a smaller arena and passes its own ranges.
struct KernelConfig {
    std::uint32_t mmap_start = 0x50000000;
    std::uint32_t mmap_limit = 0x70000000;
    std::uint32_t brk_base = 0x70000000;
    std::uint32_t brk_limit = 0x78000000;
};

// The Linux ARM EABI syscall surface Armbat implements.
//
// Guest code traps with `SVC #0`, the syscall number is in r7, arguments in
// r0-r5, and the result comes back in r0 with the kernel convention: a negative
// errno on failure. File descriptors are real host descriptors, which works
// because the guest runs inside our process.
class GuestKernel {
public:
    GuestKernel(A32Machine& machine, GuestArena& arena, KernelConfig config = {});

    bool Prepare(std::string* error);

    // Whether the guest may reach anything outside the machine. An archive can
    // be kept offline while the device stays connected, because the container
    // answers the guest's own sockets; loopback and the platform's local
    // sockets stay open, the DNS proxy and every public peer do not.
    void SetNetworkEnabled(bool enabled) { network_enabled_ = enabled; }
    bool network_enabled() const { return network_enabled_; }

    // Reads one 32-bit word of guest memory by its guest address. Diagnostics
    // use it to watch engine state that no syscall reports.
    bool ReadGuestWord(std::uint32_t address, std::uint32_t* value);

    // Connection trace for guest network descriptors (see net_trace_ below).
    void NetTraceConnect(int fd, const std::string& peer, std::int64_t opened_ms);
    void NetTraceBytes(int fd, bool sending, std::int64_t bytes);
    void NetTraceFirstBytes(int fd, bool sending, const void* data, std::size_t size);
    // Every read and write attempt, including the ones that moved nothing. A
    // peer that answered once and went quiet and a guest that stopped asking for
    // more look identical in the byte counters; the calls and their empty
    // results are what tell a stalled transfer from an abandoned one.
    void NetTraceCall(int fd, bool sending, std::int64_t result, int error);
    void NetTraceClose(int fd);
    // One line per connection that is still open and either moved bytes or has
    // outlived the watchdog tick: a socket the guest opened and forgot.
    void NetTraceSummary();

    // Translates a guest path to the host file it names. The bionic runtime uses
    // it to serve /system from the container's own sysroot; without a mapper the
    // guest sees the host filesystem unchanged. A relative *at lookup keeps
    // its directory descriptor so the mapper can identify the file it names.
    using PathMapper = std::function<std::string(const std::string&, int)>;
    void SetPathMapper(PathMapper mapper) { path_mapper_ = std::move(mapper); }

    // The path the guest should see as its own executable. The linker reads
    // /proc/self/exe to build the main-executable soinfo, and without this it
    // would find the *host* process image (app_process64 on a device), whose
    // name shows up in every loader warning.
    void SetExecutablePath(std::string path) { executable_path_ = std::move(path); }

    // Native maps readers expect the APK in /proc/self/maps, so expose its mapping.
    void SetApkMapping(std::uint32_t begin, std::uint32_t end, std::string path) {
        apk_mapping_begin_ = begin;
        apk_mapping_end_ = end;
        apk_mapping_path_ = std::move(path);
    }

    // Adds a fixed mapping line for readers that find loaded dex files by name.
    void AddNamedMapping(std::uint32_t begin, std::uint32_t end, std::string perms,
                         std::string path);

    // Marks the synthetic property area the guest kernel serves as root-owned.
    void SetPropertyArea(const std::string& host_path);

    // What the kernel has to hand a new guest thread when the guest calls
    // clone(): the parent's register file exactly as the syscall left it, the
    // child's entry point, stack and TLS. `clear_tid` is CLONE_CHILD_CLEARTID.
    struct CloneStart {
        std::array<std::uint32_t, 16> regs{};
        std::uint32_t entry = 0;
        std::uint32_t sp = 0;
        std::uint32_t tls = 0;
        std::uint32_t clear_tid = 0;
        std::uint64_t blocked_signals = 0;  // the parent's, which a clone inherits
        bool thumb = false;
        // State the kernel attached to this clone (see AttachCloneToken). It
        // travels with the start because the child runs on a host thread of its
        // own and cannot see the parent's thread_locals.
        std::shared_ptr<void> token;
    };

    // Starts the host thread for a clone(). Returns the child's tid, or 0 when
    // the thread cannot be created.
    using ThreadSpawner = std::function<std::uint32_t(const CloneStart&)>;
    void SetThreadSpawner(ThreadSpawner spawner) { thread_spawner_ = std::move(spawner); }

    // Hands the token of a clone to the child, on the child's own host thread.
    // vfork needs it: the child has to know which parent is parked on it.
    void AttachCloneToken(std::shared_ptr<void> token);

    // Called on a cloned thread's own host thread, before and after the guest
    // code runs. FinishThread performs CLONE_CHILD_CLEARTID: it clears the word
    // and wakes its futex, which is exactly what pthread_join waits on.
    void PrepareThread(std::uint32_t clear_tid);
    void FinishThread();

    // Reports every guest thread that has been parked in futex for a while.
    // Callers run this from a watchdog: a hang in a guest looks exactly like a
    // thread that never wakes, and the wait address says who owes the wakeup.
    void DumpParkedFutexes();

    // Called when the guest's boot program completes libc initialization
    // (r7 = 0x0f0100, r0 = address of the API table).
    void SetBootReadyHandler(std::function<void(std::uint32_t)> handler) {
        boot_ready_ = std::move(handler);
    }

    // Last syscall number that returned -ENOSYS: naming the missing call is the
    // difference between "libc is stuck" and "implement this one next".
    std::uint32_t LastUnimplemented() const { return last_unimplemented_; }
	
    // Takes ownership of a host descriptor created by a platform HLE call and
    // makes it eligible for guest close(), just like a descriptor from open().
    void RegisterGuestFd(int fd);

    std::uint64_t Calls() const { return calls_; }
    std::uint64_t LastNumber() const { return last_number_; }

    // The guest ended its own process: exit_group(), or a signal it raised with
    // the action the kernel gives that signal by default. What the host does
    // about it is the container's call, but the guest is not resumed: bionic's
    // abort() ends in exit_group precisely because the runtime it was running on
    // is already gone, and a process that asked to die and kept going is an
    // archive that holds its own locks from a half-torn-down runtime, makes no
    // further progress and leaves the window on its last frame for ever.
    bool ProcessExited() const { return exited_.load(std::memory_order_relaxed); }
    int ExitCode() const { return exit_code_.load(std::memory_order_relaxed); }
    int ExitSignal() const { return exit_signal_.load(std::memory_order_relaxed); }

    // Records that the process is over by a signal nothing handles, which `caller`
    // raised or takes now, and logs where that thread stands. `target` is the
    // thread it was sent to.
    void EndOnSignal(A32Machine& caller, int signal, std::uint32_t target);

    // The guest's address-space manager. A subsystem outside the kernel that
    // has to hand the guest a buffer of its own -- a whole APK asset, which is
    // megabytes -- allocates it here, where the guest's mmap does, instead of
    // carving the small HLE data area.
    GuestMemory& Memory() { return memory_; }

    // /proc/self/maps answered from the guest's own address space. Returns a
    // descriptor holding the text, or -errno.
    int ServeMaps();

    // The last few path translations, for diagnosing a library the loader could
    // not open: the mapped host path is the part the guest never sees.
    std::string RecentPaths() const;

    // The host path behind a guest path. The syscall layer translates every
    // path it opens this way, and a guest's Java half has to name the same
    // files, so it asks here instead of carrying a second table.
    std::string MapPath(const std::string& guest_path, int directory = AT_FDCWD) const;

    // The host file behind any path the guest names, a relative one included.
    std::string HostFile(std::string guest_path) {
        return MapPath(ResolveGuestPath(std::move(guest_path)));
    }

private:
    bool Handle(std::uint32_t svc, A32Machine& machine);
    std::int32_t Dispatch(std::uint32_t number, const std::uint32_t* args);
    std::int32_t DispatchPrivate(std::uint32_t number, const std::uint32_t* args);
    bool ReadString(std::uint32_t address, std::string& out) const;
    // Turns a name relative to the guest's working directory into the absolute
    // guest name of the same file.
    std::string ResolveGuestPath(std::string guest_path);
    // The same for the `*at` family: only AT_FDCWD names the working directory,
    // an explicit descriptor is the guest's own and the host resolves against it.
    std::string ResolveAtPath(std::string path, int directory);
    bool WriteGuest(std::uint32_t address, const void* data, std::size_t size);

    // Descriptors that stand in for /dev/socket/logdw. bionic's async-safe
    // logger (used by the linker and libc fatal paths) connects there and
    // writev()s a logd record; the container decodes the record and sends the
    // text to the runtime log instead of the guest's silence.
    bool IsLogSocket(int fd) const { return log_sockets_.count(fd) != 0; }
    void ForwardLogRecord(const void* data, std::size_t size);
    void TracePath(const std::string& guest_path, const std::string& host_path, int result,
                   const char* operation = nullptr);

    // Module naming for the fault report. A file the guest maps is only a
    // candidate: it becomes a module when the guest is allowed to execute out of
    // it, which the linker does with a later mprotect.
    struct PendingModule {
        std::uint32_t base;
        std::uint32_t length;
        std::string path;
    };
    void NoteFileMapping(std::uint32_t base, std::uint32_t length, int fd, bool executable);
    void PromoteExecutable(std::uint32_t address, std::uint32_t length);
    void ForgetPendingModules(std::uint32_t address, std::uint32_t length);

    // Descriptor ownership. A guest descriptor is the host's descriptor number,
    // and the two spaces overlap: a guest that closes a number it was never
    // handed closes a socket the host still holds -- liblog's, a Java stream, a
    // surface's -- and the container either goes silent or dies in fdsan with
    // nothing of the guest left in the record. Only the numbers the guest opened
    // are closable by it, which is also what a real kernel says: EBADF.
    //
    // Each descriptor also carries the open file description it stands on, so
    // that a second descriptor made by dup() or fcntl(F_DUPFD) can share it. The
    // description, not the number, owns the file position, and the container
    // answers a regular-file read with several host reads when the storage
    // returns a short one -- two threads on one description would interleave
    // there and each would read a stream shifted by the other's bytes.
    // One open file description: the identity every descriptor made by dup()
    // shares, and what a read holds while it completes.
    struct FileDescription {
        std::mutex mutex;
        // Whether the host calls this a regular file, asked once and remembered.
        // The stat is not the cost -- 0.6 us -- but on Android's FUSE-backed
        // storage a stat in front of every read drops the page cache the previous
        // read filled: the same 4 KiB read went from 2 us to 88 us, and a guest
        // folding over an asset bundle does it thousands of times a second.
        std::atomic<int> regular{-1};

        // A descriptor the guest can only read does not need the host to hold the
        // position: every read comes from the window below and every seek is
        // answered here. A descriptor it can write keeps the host's position,
        // because the host is then the only thing that must agree with itself.
        bool read_only = false;
        ReadWindow window;
    };
    using DescriptionLock = std::shared_ptr<FileDescription>;
    void TrackGuestFd(int fd, DescriptionLock description = nullptr, bool read_only = false);
    void ForgetGuestFd(int fd);
    bool IsGuestFd(int fd) const;
    DescriptionLock DescriptionOf(int fd) const;

    // /dev/ashmem. Android 15+ denies untrusted_app the ashmem_device class, so
    // an app can no longer open the device the platform still exposes; memfd is
    // the replacement. A 32-bit guest built for the ashmem era -- NVIDIA's
    // launcher opens it for everything shared between its processes -- asks for
    // the device and its control ioctls, and has no way to know they are gone.
    // The container creates the region as a memfd and answers the ashmem
    // requests itself, which is the same object the driver used to hand out:
    // an anonymous, size-settable, mappable file.
    struct AshmemRegion {
        std::string name;
        std::uint64_t size = 0;
        std::uint32_t protection = 0;
    };
    int CreateAshmemRegion();
    // Answers request when both the descriptor and the request are ashmem's.
    // False leaves the call to the ordinary ioctl path.
    bool AshmemIoctl(int fd, std::uint32_t request, std::uint32_t argument,
                     std::int32_t* result);

    // Whether this description reads like a regular file, resolved once. Named
    // apart from IsRegularFile because that one asks the host, and asking the
    // host on every read is what cost an asset-heavy guest 40x its I/O.
    bool DescriptionRegular(int fd, const DescriptionLock& description);

    // read() for a regular descriptor: serves the request from the description's
    // window when it is there and fills the window when it is not. Returns what
    // the host read returned, or -errno.
    std::int32_t ReadWindowed(int fd, FileDescription& description, std::uint8_t* out,
                              std::uint32_t length);

    // Moves a read-only description's position without asking the host, which is
    // where the window left it. False when the answer needs the host.
    bool MoveWindowedPosition(FileDescription& description, std::int64_t offset, int whence,
                              std::int64_t* result);

    // A write through any descriptor of a regular file makes every window stale.
    void NoteWriteTo(int fd);

    // read() and pread() as the guest's kernel answers them. Members because the
    // read has to hold the open file description still while it completes.
    std::int32_t ReadInto(int fd, std::uint32_t buffer, std::uint32_t count);
    std::int32_t PreadInto(int fd, std::uint32_t buffer, std::uint32_t count,
                           std::uint64_t offset);

    // Records that the guest's process is over. Every thread that reads this
    // afterwards stops asking the guest for anything; the container ends the
    // session.
    void EndProcess(int code, int signal);

    A32Machine& machine_;
    GuestArena& arena_;
    GuestMemory memory_;
    PathMapper path_mapper_;
    std::string executable_path_;
    std::uint32_t apk_mapping_begin_ = 0;
    std::uint32_t apk_mapping_end_ = 0;
    std::string apk_mapping_path_;
    struct NamedMapping {
        std::uint32_t begin = 0;
        std::uint32_t end = 0;
        std::string perms;
        std::string path;
    };
    std::vector<NamedMapping> named_mappings_;
    std::uint64_t property_area_dev_ = 0;
    std::uint64_t property_area_ino_ = 0;
    void PresentHostStat(struct stat& host) const;
    std::function<void(std::uint32_t)> boot_ready_;
    std::unordered_set<int> log_sockets_;
    // Bumped by every write to a regular file; a window carries the generation it
    // was filled at and is not used across one.
    std::atomic<std::uint64_t> io_generation_{0};
    mutable std::mutex fds_mutex_;
    std::unordered_map<int, DescriptionLock> guest_fds_;
    // Regions served for /dev/ashmem, by the descriptor the guest was handed.
    mutable std::mutex ashmem_mutex_;
    std::unordered_map<int, AshmemRegion> ashmem_regions_;
    // The archive's own network switch, set before the kernel is built.
    bool network_enabled_ = true;
    // A guest socket is the host's socket, so the syscall layer is the only
    // place that sees a connection begin and end. A stalled download and an SDK
    // that is simply waiting look identical without this: one line per
    // connection at close, naming the peer, how long it lived and how many bytes
    // crossed it. Slots are indexed by descriptor and touched with atomics, so
    // the byte counters cost one fetch_add on a path that already traps.
    struct NetTrace {
        std::atomic<std::uint64_t> rx{0};
        std::atomic<std::uint64_t> tx{0};
        std::atomic<std::int64_t> opened_ms{0};
        std::atomic<bool> active{false};
        // First record in each direction is classified by its first byte: a TLS
        // record header says whether the handshake ever began (0x16) or the peer
        // refused it (0x15) before any byte was read, and the payload itself is
        // never logged.
        std::atomic<bool> first_tx{false};
        std::atomic<bool> first_rx{false};
        // Calls in each direction, with the ones that moved nothing kept apart:
        // `recv=12(9,0)` is a guest polling a socket with no data, `recv=1(0,0)`
        // is a guest that read once and never came back, which is the shape of a
        // transfer its own protocol stack abandoned.
        std::atomic<std::uint64_t> recv_calls{0};
        std::atomic<std::uint64_t> recv_empty{0};
        std::atomic<std::uint64_t> recv_eof{0};
        std::atomic<std::uint64_t> send_calls{0};
        std::atomic<std::uint64_t> send_empty{0};
        // Written once when the connection opens and read later by the watchdog.
        // Slot reuse is the reason the mutex below exists: a descriptor closed and
        // reopened in the same slot would otherwise be described by the peer of
        // the connection that just went away.
        char peer[48]{};
        // The thread that opened the connection. A socket whose bytes stop
        // moving is either pooled by a live thread or abandoned by a dead one,
        // and the watchdog names threads by tid, so this is what links the two.
        int owner_tid = 0;
    };
    static constexpr int kNetTraceSlots = 512;
    NetTrace net_trace_[kNetTraceSlots];
    // Guards the whole slot, not just its text: the close path and the watchdog
    // copy every field of a slot under this lock, and a connect resets every
    // field under it too, so a descriptor that is closed and reopened cannot be
    // described half by the old connection and half by the new one.
    mutable std::mutex net_trace_mutex_;
    // When each slot was last summarised. Cleared when the slot is reused, so the
    // first line about a new connection is never withheld by the previous one's
    // throttle window.
    std::atomic<std::int64_t> net_summary_ms_[kNetTraceSlots]{};
    // Descriptions for descriptors the guest did not open: they take part in the
    // position lock but must never look closable to the guest.
    mutable std::unordered_map<int, DescriptionLock> fallback_descriptions_;
    // Every guest thread reaches open/stat/mkdir, and the last few translations
    // are read by the watchdog: an unlocked push_back here is two threads
    // resizing the same vector, which is a corrupted host heap and a report
    // that cannot be trusted.
    mutable std::mutex paths_mutex_;
    std::vector<std::string> path_traces_;
    // Failed lookups are logged once per operation/path/error so a startup stuck
    // in a retry loop cannot flood the log.
    std::unordered_set<std::string> logged_path_failures_;
    // The guest's working directory, in guest paths. A real kernel keeps one per
    // process, and a guest that chdir()s into its own data folder then reads
    // names relative to it expects the same. The host's own working directory is
    // not the guest's, so the path is translated through the mapper on every use
    // instead of being handed to the host.
    mutable std::mutex cwd_mutex_;
    std::string cwd_ = "/";
    std::mutex modules_mutex_;
    std::vector<PendingModule> pending_modules_;
    ThreadSpawner thread_spawner_;
    // Startup visibility: the first time each syscall number is used, and the
    // first few clone() attempts. A launch that stalls is almost always a
    // syscall the guest expected a different answer from.
    //
    // One flag per number instead of a set: every guest thread dispatches
    // through this single kernel, and two concurrent inserts into one
    // unordered_set tear its buckets apart. Ordinary ARM numbers and armbat's
    // private range get separate halves of the array.
    static constexpr std::size_t kTraceNumbers = 512;
    static constexpr std::size_t kTracePrivate = 512;
    std::atomic<bool> traced_syscalls_[kTraceNumbers + kTracePrivate]{};
    std::atomic<bool> exited_{false};
    std::atomic<int> exit_code_{0};
    std::atomic<int> exit_signal_{0};
    int clone_logs_ = 0;
    std::uint64_t calls_ = 0;
    std::uint64_t last_number_ = 0;
    std::uint32_t last_unimplemented_ = 0;
};

}  // namespace armbat
