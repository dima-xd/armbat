#include "armbat/guest_container.h"

#include <charconv>
#include <chrono>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <android/log.h>

#include "armbat/log.h"
#include "armbat/kernel_helpers.h"
#include <dynarmic/interface/exclusive_monitor.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <array>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/bionic_boot.h"
#include "armbat/dynamic_loader.h"
#include "armbat/elf32_loader.h"
#include "armbat/elf32_sections.h"
#include "armbat/guest_apk.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_cpu.h"
#include "armbat/native_lookup.h"
#include "armbat/guest_heap.h"
#include "armbat/guest_sysroot.h"
#include "armbat/handles.h"
#include "armbat/guest_kernel.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_paths.h"
#include "armbat/guest_pthread.h"
#include "armbat/guest_properties.h"
#include "armbat/guest_signal.h"
#include "armbat/crash_handler.h"
#include "armbat/debug_server.h"
#include "armbat/hle.h"
#include "guest_unwind.h"
#include "guest_attach.h"
#include "armbat/jni_bridge.h"
#include "armbat/trace.h"

namespace armbat {
namespace {

void Put16(std::vector<std::uint8_t>& out, std::size_t offset, std::uint16_t value) {
    out[offset] = static_cast<std::uint8_t>(value);
    out[offset + 1] = static_cast<std::uint8_t>(value >> 8);
}

void Put32(std::vector<std::uint8_t>& out, std::size_t offset, std::uint32_t value) {
    out[offset] = static_cast<std::uint8_t>(value);
    out[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    out[offset + 2] = static_cast<std::uint8_t>(value >> 16);
    out[offset + 3] = static_cast<std::uint8_t>(value >> 24);
}

// ART maps compiled OAT images for the application's dex files on API 24. The
// guest has no dex2oat, so synthesize the minimal ELF32 OAT view the runtime
// contracts require, with the dex bytes in their normal on-disk layout.
std::vector<std::uint8_t> BuildOatElf(const std::string& location,
                                     const std::vector<std::uint8_t>& dex) {
    const std::size_t oat_off = 0x1000;
    constexpr std::size_t kHeaderSize = 0x48;
    const std::size_t location_size = location.size();
    const std::size_t entry_size = 4 + location_size + 16;
    const std::size_t dex_off = (oat_off + kHeaderSize + entry_size + 3) & ~std::size_t{3};
    const std::size_t dex_end = dex_off + dex.size();
    const std::size_t oatexec_off = (dex_end + 0xfff) & ~std::size_t{0xfff};
    const std::size_t oatlastword_off = oatexec_off + 0x1000;
    std::vector<std::uint8_t> out(oatlastword_off + 4, 0);

    static constexpr char kNames[] = "\0oatdata\0oatexec\0oatlastword";
    constexpr std::size_t kStrOff = 0xc0;
    constexpr std::size_t kSymOff = 0xe0;
    constexpr std::size_t kHashOff = 0xa4;
    constexpr std::size_t kDynOff = 0x74;
    const std::uint32_t oat_data = static_cast<std::uint32_t>(oat_off);
    const std::uint32_t oat_exec = static_cast<std::uint32_t>(oatexec_off);
    const std::uint32_t oat_last = static_cast<std::uint32_t>(oatlastword_off);

    // ELF32 header.
    out[0] = 0x7f;
    out[1] = 'E';
    out[2] = 'L';
    out[3] = 'F';
    out[4] = 1;
    out[5] = 1;
    out[6] = 1;
    out[7] = 3;
    Put16(out, 16, 3);
    Put16(out, 18, 40);
    Put32(out, 20, 1);
    Put32(out, 24, 0);
    Put32(out, 28, 52);
    Put32(out, 32, 0);
    Put16(out, 40, 52);
    Put16(out, 42, 32);
    Put16(out, 44, 2);

    // PT_LOAD covers the whole image; PT_DYNAMIC exposes the three tables.
    const std::size_t load = 52;
    Put32(out, load + 0, 1);
    Put32(out, load + 4, 0);
    Put32(out, load + 8, 0);
    Put32(out, load + 12, 0);
    Put32(out, load + 16, static_cast<std::uint32_t>(out.size()));
    Put32(out, load + 20, static_cast<std::uint32_t>(out.size()));
    Put32(out, load + 24, 5);
    Put32(out, load + 28, 0x1000);
    const std::size_t dynamic = 52 + 32;
    Put32(out, dynamic + 0, 2);
    Put32(out, dynamic + 4, static_cast<std::uint32_t>(kDynOff));
    Put32(out, dynamic + 8, static_cast<std::uint32_t>(kDynOff));
    Put32(out, dynamic + 12, static_cast<std::uint32_t>(kDynOff));
    Put32(out, dynamic + 16, 48);
    Put32(out, dynamic + 20, 48);
    Put32(out, dynamic + 24, 4);
    Put32(out, dynamic + 28, 4);

    Put32(out, kDynOff + 0, 4);
    Put32(out, kDynOff + 4, static_cast<std::uint32_t>(kHashOff));
    Put32(out, kDynOff + 8, 5);
    Put32(out, kDynOff + 12, static_cast<std::uint32_t>(kStrOff));
    Put32(out, kDynOff + 16, 6);
    Put32(out, kDynOff + 20, static_cast<std::uint32_t>(kSymOff));
    Put32(out, kDynOff + 24, 10);
    Put32(out, kDynOff + 28, 29);
    Put32(out, kDynOff + 32, 11);
    Put32(out, kDynOff + 36, 16);
    Put32(out, kDynOff + 40, 0);
    Put32(out, kDynOff + 44, 0);

    // One bucket chains the three exported OAT symbols.
    Put32(out, kHashOff + 0, 1);
    Put32(out, kHashOff + 4, 4);
    Put32(out, kHashOff + 8, 1);
    Put32(out, kHashOff + 12, 0);
    Put32(out, kHashOff + 16, 2);
    Put32(out, kHashOff + 20, 3);
    Put32(out, kHashOff + 24, 0);

    std::memcpy(out.data() + kStrOff, kNames, sizeof(kNames) - 1);
    const std::uint32_t values[3] = {oat_data, oat_exec, oat_last};
    const char* name_offsets[3] = {kNames + 1, kNames + 9, kNames + 17};
    for (int index = 0; index < 3; ++index) {
        const std::size_t sym = kSymOff + (index + 1) * 16;
        Put32(out, sym + 0, static_cast<std::uint32_t>(name_offsets[index] - kNames));
        Put32(out, sym + 4, values[index]);
        Put32(out, sym + 8, 0);
        out[sym + 12] = 0x10;
        Put16(out, sym + 14, 1);
    }

    // OAT header and its single dex table entry.
    std::memcpy(out.data() + oat_off, "oat\n079\0", 8);
    Put32(out, oat_off + 0x0c, 3);
    Put32(out, oat_off + 0x10, 1);
    Put32(out, oat_off + 0x14, 1);
    Put32(out, oat_off + 0x18, static_cast<std::uint32_t>(oatexec_off - oat_off));
    Put32(out, oat_off + 0x44, 0);
    const std::size_t entry = oat_off + kHeaderSize;
    Put32(out, entry, static_cast<std::uint32_t>(location_size));
    std::memcpy(out.data() + entry + 4, location.data(), location_size);
    Put32(out, entry + 4 + location_size, 0);
    Put32(out, entry + 8 + location_size, static_cast<std::uint32_t>(dex_off - oat_off));
    Put32(out, entry + 12 + location_size, 0);
    Put32(out, entry + 16 + location_size, 0);
    std::memcpy(out.data() + dex_off, dex.data(), dex.size());
    return out;
}

// The archive's own network switch. Set from Java before the container boots;
// the kernel is built later and reads it once.
std::atomic<bool> g_guest_network_enabled{true};

// The container's address space inside the guest arena. It is laid out once and
// never changes: a library loaded for one APK must not collide with the heap,
// the kernel's mmap region or a thread stack.
constexpr std::uint32_t kTrapAddr = 0x00f00000;
constexpr std::uint32_t kStubAddr = 0x00e00000;
constexpr std::uint32_t kDataAddr = 0x00500000;
constexpr std::uint32_t kMainStackAddr = 0x00800000;
constexpr std::uint32_t kMainStackSize = 0x00040000;
// Native maps readers expect the APK in /proc/self/maps; one read-only page
// keeps that entry truthful without copying the whole archive at boot.
constexpr std::uint32_t kApkMapAddr = 0x00a00000;
constexpr std::uint32_t kApkMapSize = 0x00001000;
constexpr std::uint32_t kHeapBase = 0x02000000;
constexpr std::uint32_t kHeapSize = 0x04000000;      // 64 MiB
constexpr std::uint32_t kDlopenBase = 0x06000000;    // images grow upward
// A 32-bit guest is meant to have the whole 4 GiB to spend, and a modern game
// spends it: the linker maps each library's whole reservation, jemalloc keeps
// arenas of hundreds of megabytes, and every thread stack is two. A 256 MiB
// window ran out while the menu was still loading -- pthread_create began
// answering "Out of memory" -- so the window is most of the address space.
constexpr std::uint32_t kMmapBase = 0x20000000;
constexpr std::uint32_t kMmapEnd = 0xC0000000;
constexpr std::uint32_t kBrkBase = 0xC0000000;       // 256 MiB of brk
constexpr std::uint32_t kBrkEnd = 0xD0000000;

constexpr std::uint32_t kHaltInstruction = 0xEFFFFFFFu;
constexpr std::uint64_t kUnlimitedTicks = 1ull << 60;

// The contexts the guest lends to platform threads. They live in guest memory
// because the lenders write them, and the container reads them through the same
// mapping; the page is between the main stack and the stub region, which nothing
// else claims.
constexpr std::uint32_t kWorkerJobsAddr = 0x00d00000;
// One context per platform thread inside a guest call: a guest thread parked on
// a futex, lending its stack and TLS. Boot creates kWorkerSlots and the pool
// grows on demand up to kWorkerSlotLimit, which is what the context page holds.
constexpr std::uint32_t kWorkerSlots = 6;
constexpr std::uint32_t kWorkerSlotLimit = 96;
// Growth starts once fewer than a quarter of the slots are free, and each round
// adds as many as the pool has, so a burst is met in a few doubling rounds.
constexpr std::size_t kWorkerSlotFloorMin = 3;
constexpr std::uint32_t kWorkerSlotStepMin = 8;
// How long a thread that finds no free slot waits for growth, and how long a
// growth round waits for its lenders, since the grower's own call waits too.
constexpr auto kWorkerSlotWait = std::chrono::seconds(1);
// How long boot waits for its lenders. Past either wait, a late lender keeps its
// slot and joins the pool whenever it reports.
constexpr auto kLenderReadyWait = std::chrono::seconds(10);

// Mirror of `struct armbat_context` in runtime/guest/attach.c: the two sides
// talk through one page, so the layout is a contract, not an implementation
// detail.
struct WorkerContext {
    std::uint32_t ready;
    std::uint32_t tls;
    std::uint32_t sp;
    std::uint32_t park;
    // The lender's own tid, published before `ready`. Guest code running on a
    // borrowed context reads this thread's TLS, so every pthread_self() inside
    // the guest -- and the tid bionic caches in the pthread it returns -- names
    // the lender, not the platform thread that is actually executing. That is
    // what the two tables below undo for thread-directed signals.
    std::uint32_t tid;
};

static_assert(sizeof(WorkerContext) == 20, "the guest lender stub expects this layout");

// Slot-indexed: the lender's guest tid, and the tid of the platform thread that
// is running guest code on the lender's stack right now (0 when nobody is).
// Sized for the limit, since growth adds slots up to it.
std::atomic<std::uint32_t> g_lender_tid[kWorkerSlotLimit];
std::atomic<std::uint32_t> g_borrower_tid[kWorkerSlotLimit];
// How many nested guest calls the current borrower is running on the slot's
// context. Zero while the platform thread is back in host/Java code.
std::atomic<std::uint32_t> g_borrower_guest_depth[kWorkerSlotLimit];
// Serializes signal routing with the borrower's entry/exit transitions, and
// wakes a borrower waiting for the parked lender to finish a handler.
std::mutex g_context_routing_mutex;
std::condition_variable g_context_routing_cv;
static_assert(kWorkerSlotLimit * sizeof(WorkerContext) <= 0x1000,
              "the contexts must fit one page");
// The pthread_t outputs live in the same page, right after the contexts. They used
// to start at a fixed 0x100, which is inside the array: pthread_create wrote its
// answer into the ready/tls/sp/park words of the last contexts, so those lenders
// parked on a pointer instead of a zero and never slept -- five threads spun at a
// full core each -- and a borrowed context handed the engine a pthread_t as its
// TLS base and stack pointer.
constexpr std::uint32_t kWorkerThreadIds = kWorkerSlotLimit * sizeof(WorkerContext);
static_assert(kWorkerThreadIds + kWorkerSlotLimit * sizeof(std::uint32_t) <= 0x1000,
              "the thread ids must fit the context page");

// A library whose JNI_OnLoad has not run yet. The path is what System.load
// asks for, the file name what System.loadLibrary asks for; the soname is what
// the image calls itself, which can differ from its file name (the archive's
// libunity.so names itself libunity_proxy.so).
struct PendingOnLoad {
    std::string path;
    std::string file;
    std::string soname;
    std::uint32_t entry = 0;
};

// Reads a whole file into memory. Used to inspect an application library's
// dynamic symbols: on the bionic path the guest's linker owns the mapping, so
// the file is the only place its export names can be read from.
std::vector<unsigned char> ReadWholeFile(const std::string& path) {
    std::vector<unsigned char> bytes;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return bytes;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || info.st_size <= 0) {
        ::close(fd);
        return bytes;
    }
    bytes.resize(static_cast<std::size_t>(info.st_size));
    std::size_t filled = 0;
    while (filled < bytes.size()) {
        const ssize_t count = ::read(fd, bytes.data() + filled, bytes.size() - filled);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (count == 0) {
            break;
        }
        filled += static_cast<std::size_t>(count);
    }
    ::close(fd);
    bytes.resize(filled);
    return bytes;
}

// Replaces a small text file in the container's own directory. The files that
// describe the emulated device to the guest are written this way: they are
// regenerated on every boot, so a stale one from an older container never lies
// about the core the JIT currently implements.
bool WriteTextFile(const std::string& path, const std::string& text) {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    std::size_t written = 0;
    while (written < text.size()) {
        const ssize_t count = ::write(fd, text.data() + written, text.size() - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    ::close(fd);
    return true;
}

bool WriteBinaryFile(const std::string& path, const void* data, std::size_t size) {
    static std::atomic<std::uint64_t> sequence{0};
    const std::string temporary =
        path + ".tmp." + std::to_string(::getpid()) + "." +
        std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    const int fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    std::size_t written = 0;
    const auto* bytes = static_cast<const unsigned char*>(data);
    while (written < size) {
        const ssize_t count = ::write(fd, bytes + written, size - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            ::unlink(temporary.c_str());
            return false;
        }
        written += static_cast<std::size_t>(count);
    }
    if (::close(fd) != 0 || ::rename(temporary.c_str(), path.c_str()) != 0) {
        ::unlink(temporary.c_str());
        return false;
    }
    return true;
}

bool IsClassesDexName(const std::string& name) {
    if (name.rfind("classes", 0) != 0 || name.size() <= 8 ||
        name.compare(name.size() - 4, 4, ".dex") != 0) {
        return false;
    }
    for (std::size_t index = 7; index < name.size() - 4; ++index) {
        if (name[index] < '0' || name[index] > '9') {
            return false;
        }
    }
    return true;
}

bool WriteGuestPropertyArea(const std::string& path) {
    struct Entry {
        std::string name;
        std::string value;
    };
    std::vector<Entry> entries;
    for (unsigned index = 0;; ++index) {
        std::string name;
        std::string value;
        if (!ResolveGuestPropertyAt(index, &name, &value)) {
            break;
        }
        if (name.empty() || name.size() > 31 || value.size() > 91) {
            continue;
        }
        entries.push_back({std::move(name), std::move(value)});
    }
    const std::uint32_t count = static_cast<std::uint32_t>(entries.size());
    const std::uint64_t table = 32 + static_cast<std::uint64_t>(count) * 4;
    const std::uint64_t total = std::max<std::uint64_t>(128, table + count * 128);
    std::vector<unsigned char> image(static_cast<std::size_t>(total), 0);
    const auto put32 = [&image](std::uint64_t offset, std::uint32_t value) {
        image[offset] = static_cast<unsigned char>(value & 0xff);
        image[offset + 1] = static_cast<unsigned char>((value >> 8) & 0xff);
        image[offset + 2] = static_cast<unsigned char>((value >> 16) & 0xff);
        image[offset + 3] = static_cast<unsigned char>((value >> 24) & 0xff);
    };
    put32(0, count);
    put32(4, 1);
    put32(8, 0x504f5250u);
    put32(12, 0x45434f76u);
    std::uint64_t offset = table;
    for (std::uint32_t index = 0; index < count; ++index) {
        const Entry& entry = entries[index];
        put32(32 + static_cast<std::uint64_t>(index) * 4,
              (static_cast<std::uint32_t>(entry.name.size()) << 24) |
                  static_cast<std::uint32_t>(offset));
        std::memcpy(image.data() + offset, entry.name.c_str(), entry.name.size() + 1);
        put32(offset + 32, static_cast<std::uint32_t>(entry.value.size()) << 24);
        if (!entry.value.empty()) {
            std::memcpy(image.data() + offset + 36, entry.value.data(), entry.value.size());
        }
        offset += 128;
    }
    return WriteBinaryFile(path, image.data(), image.size());
}

std::string ContentTag(const std::vector<unsigned char>& bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::string StageRepairedGuestLibrary(const std::string& root, const std::string& original,
                                      const std::vector<unsigned char>& image) {
    if (root.empty()) {
        return {};
    }
    const std::size_t slash = original.find_last_of('/');
    const std::string name =
        slash == std::string::npos ? original : original.substr(slash + 1);
    if (name.empty()) {
        return {};
    }
    const std::string directory = root + "/guest-libs/" + ContentTag(image);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error && !std::filesystem::is_directory(directory)) {
        return {};
    }
    const std::string target = directory + "/" + name;
    struct stat info {};
    if (::stat(target.c_str(), &info) == 0 && S_ISREG(info.st_mode) &&
        info.st_size == static_cast<off_t>(image.size())) {
        return target;
    }
    if (!WriteBinaryFile(target, image.data(), image.size())) {
        ARMBAT_LOG_WARN("Armbat", "guest library %s: cannot stage repaired image",
                            original.c_str());
        return {};
    }
    return target;
}

bool PrepareGuestLibraryForLinker(const std::string& root, const std::string& path,
                                  std::vector<unsigned char>* image, std::string* load_path,
                                  std::string* error) {
    *load_path = path;
    if (!RepairElf32SectionHeaders(image)) {
        return true;
    }
    const std::string staged = StageRepairedGuestLibrary(root, path, *image);
    if (staged.empty()) {
        if (error != nullptr) {
            *error = "cannot stage repaired guest library " + path;
        }
        return false;
    }
    ARMBAT_LOG_INFO("Armbat", "guest library %s: repaired ELF section table", path.c_str());
    *load_path = staged;
    return true;
}

// The per-CPU symlinks, the shared policy and a relative openat() all
// name the same sysfs file. Use its identity even when the spelling differs.
using CpuMaxFreqFiles = std::map<std::pair<dev_t, ino_t>, std::string>;

// Some kernels report different hardware limits to different reader threads.
// A guest sizing a worker pool should see the same cores before and after a
// thread is named. Take the limits at boot, alongside the online CPU list.
// If the set is incomplete, keep the host's behaviour for the entire set.
CpuMaxFreqFiles SnapshotCpuMaxFreq(const std::string& cache_dir, int cores) {
    CpuMaxFreqFiles files;
    for (int cpu = 0; cpu < cores; ++cpu) {
        const std::string name = "cpu" + std::to_string(cpu);
        const std::string path = "/sys/devices/system/cpu/" + name + "/cpufreq/cpuinfo_max_freq";
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0) {
            return {};
        }
        const auto [entry, first] =
            files.emplace(std::pair{info.st_dev, info.st_ino}, cache_dir + "/" + name + "-max-freq");
        if (!first) {
            continue;
        }

        const auto bytes = ReadWholeFile(path);
        std::string value(bytes.begin(), bytes.end());
        if (value.ends_with('\n')) {
            value.pop_back();
        }
        unsigned khz = 0;
        const char* end = value.data() + value.size();
        const auto [ptr, error] = std::from_chars(value.data(), end, khz);
        if (error != std::errc{} || ptr != end || khz == 0) {
            return {};
        }
        // Replace the previous boot's read-only copy.
        const std::string& file = entry->second;
        if ((::unlink(file.c_str()) != 0 && errno != ENOENT) ||
            !WriteTextFile(file, value + "\n") || ::chmod(file.c_str(), 0444) != 0) {
            return {};
        }
    }
    return files;
}

}  // namespace

// The container whose contexts platform threads borrow. A thread-local context
// can outlive it only while the process tears down, and giving a slot back to a
// destroyed container would be a use-after-free. The pointer is opaque here
// because the implementation type is private to GuestContainer.
std::atomic<void*> g_context_owner{nullptr};

struct GuestContainer::Impl {
    ~Impl() {
        // The builder reads `machine` and `arena`: it has to be gone before they
        // are, and a container that is torn down while a spare is being built
        // would otherwise finish the build on freed state.
        StopSpareBuilder();
        g_context_owner.store(nullptr, std::memory_order_release);
    }

    bool Start(std::string* error) {
        if (ready) {
            return true;
        }
        g_context_owner.store(this, std::memory_order_release);
        if (!arena.Ok()) {
            *error = arena.Error() != nullptr ? arena.Error() : "cannot reserve the arena";
            return false;
        }
        if (!arena.Reserve(GuestArena::kMirrorBase,
                           static_cast<std::uint64_t>(GuestArena::kMirrorEnd) -
                               GuestArena::kMirrorBase)) {
            *error = "cannot reserve the direct mirror range";
            return false;
        }
        if (!arena.Map(kTrapAddr, 0x1000) || !arena.Map(kMainStackAddr, kMainStackSize) ||
            !arena.Map(kDataAddr, 0x1000)) {
            *error = "cannot map the trap page, the stack or the data page";
            return false;
        }
        std::memcpy(arena.Ptr(kTrapAddr), &kHaltInstruction, sizeof(kHaltInstruction));
        if (!InstallKernelHelpers(arena)) {
            *error = "cannot map the kernel helper page";
            return false;
        }

        // The crash handler is installed before the first Jit exists. dynarmic
        // puts its own SIGSEGV handler on top when a Jit is built -- fastmem
        // needs it to catch an access to a page the container never committed
        // and recompile that site for the callback path -- and it chains to
        // whatever was installed before it. Ours is therefore the report for
        // everything dynarmic does not claim, and it hands the fault on to the
        // platform (ART recovers from some of them) instead of ending the
        // process by itself.
        InstallCrashHandler();
        machine = std::make_unique<A32Machine>(arena);
        SetCrashMachine(machine.get());
        machine->SetSp(kMainStackAddr + kMainStackSize - 64);
        machine->SetReturnTrap(kTrapAddr);

        heap = std::make_unique<GuestHeap>(arena, kHeapBase, kHeapSize);
        std::string heap_error;
        if (!heap->Init(&heap_error)) {
            *error = "heap: " + heap_error;
            return false;
        }

        hle = std::make_unique<HleRegistry>(*machine, arena, kStubAddr);

        // Signal delivery has to exist before the first guest thread does: the
        // guest's collectors and runtimes stop threads with pthread_kill from
        // the moment they initialize, and the main thread is one of the threads
        // they stop.
        InitGuestSignals(arena);
        machine->SetSafePointHandler([this](A32Machine& taker) {
            if (const int signal = DeliverGuestSignals(taker); signal != 0) {
                kernel->EndOnSignal(taker, signal, static_cast<std::uint32_t>(::gettid()));
                taker.Stop();
            }
        });
        RegisterLiveGuestThread(*machine);

        loader = std::make_unique<Elf32Loader>(arena);
        AddSystemLibraries(*loader);
        dynamic = std::make_unique<DynamicLoader>(*machine, arena, *loader, kDlopenBase);
        dynamic->RegisterFunctions(*hle);
        // The embedded unwind helper imports the bionic stdio/compat symbols
        // (__sF among them) while it is mapped below, so they have to resolve
        // before it is opened. The guest's own libc is not loaded yet.
        RegisterExtraFunctions(*hle);

        loader->SetImportResolver([this](std::string_view name) {
            if (const std::uint32_t address = dynamic->Resolve(name); address != 0) {
                return address;
            }
            return hle->Resolve(name);
        });

        // Before the archive: its C++ runtime resolves `_Unwind_*` when the image
        // is mapped, and the only implementation available is this one.
        std::string unwind_error;
        if (dynamic->OpenEmbedded(guest_unwind::kUnwindImage,
                                  sizeof(guest_unwind::kUnwindImage), "libarmbat_unwind.so",
                                  &unwind_error) == 0) {
            *error = "unwind: " + unwind_error;
            return false;
        }

        std::string hle_error;
        if (!hle->Prepare(&hle_error)) {
            *error = "hle: " + hle_error;
            return false;
        }

        kernel = std::make_unique<GuestKernel>(
            *machine, arena, KernelConfig{kMmapBase, kMmapEnd, kBrkBase, kBrkEnd});
        kernel->SetNetworkEnabled(g_guest_network_enabled.load(std::memory_order_relaxed));
        ARMBAT_LOG_INFO("Armbat", "network: guest sockets %s",
                        kernel->network_enabled() ? "allowed" : "blocked");
        std::string kernel_error;
        if (!kernel->Prepare(&kernel_error)) {
            *error = "kernel: " + kernel_error;
            return false;
        }
        // bionic's pthread_create is a clone() syscall. Each guest thread gets a
        // host thread of its own, running its own machine over the same arena;
        // the kernel hands over the parent's register file and the child's own
        // stack and TLS.
        kernel->SetThreadSpawner([this](const GuestKernel::CloneStart& start) -> std::uint32_t {
            A32Machine::Config config = machine->Settings();
            std::uint32_t processor = 0;
            std::shared_ptr<A32Machine> reused;
            {
                const std::lock_guard lock(processor_mutex);
                if (!free_processors.empty()) {
                    processor = free_processors.back();
                    free_processors.pop_back();
                } else {
                    processor = next_processor_id.fetch_add(1);
                    if (processor >= A32Machine::Config::kProcessorLimit) {
                        ARMBAT_LOG_ERROR("Armbat",
                                            "clone: refused, %u guest threads already exist",
                                            processor);
                        return 0;
                    }
                }
                NoteProcessorTaken(processor);
                // Same as TakeProcessor: tell the builder a spare is gone.
                processor_cv.notify_one();
                // The slot is recycled, so the thread that ran on it last left
                // its translations behind: same libraries, same decoder.
                if (const auto warm = warm_machines.find(processor); warm != warm_machines.end()) {
                    reused = warm->second;
                    warm_machines.erase(warm);
                }
            }
            config.processor_id = processor;
            std::shared_ptr<A32Machine> child;
            if (reused != nullptr) {
                child = reused;
                child->ResetForThread();
            } else {
                // See AttachMachine: a cold build here means the pool was empty
                // when a guest thread needed one.
                ARMBAT_LOG_INFO("Armbat", "machine: built for slot %u (pool miss)", processor);
                child = std::make_shared<A32Machine>(arena, config);
            }
            child->SetTickBudget(kUnlimitedTicks);
            child->CopySvcHandlersFrom(*machine);
            child->CopySafePointHandlerFrom(*machine);
            child->SetReturnTrap(machine->ReturnTrap());
            child->SetBlockedSignals(start.blocked_signals);
            {
                const std::lock_guard lock(spawned_mutex);
                spawned.push_back(child);
            }
            // clone() has to return the child's tid, so the parent waits for the
            // new thread to exist rather than for it to start working.
            auto tid_ready = std::make_shared<std::promise<std::uint32_t>>();
            std::future<std::uint32_t> tid = tid_ready->get_future();
            std::thread([this, child, start, tid_ready] {
                const std::uint32_t self = static_cast<std::uint32_t>(::gettid());
                // Before the parent learns the tid: it may signal it at once.
                armbat::RegisterLiveGuestThread(*child);
                tid_ready->set_value(self);
                kernel->PrepareThread(start.clear_tid);
                kernel->AttachCloneToken(start.token);
                ARMBAT_LOG_INFO("Armbat",
                                    "clone: tid=%u entry=0x%08x sp=0x%08x tls=0x%08x thumb=%d",
                                    self, start.entry, start.sp, start.tls, start.thumb ? 1 : 0);
                child->EnterClonedThread(start.regs, start.entry, start.sp, start.tls,
                                         start.thumb);
                armbat::UnregisterLiveGuestThread(*child);
                if (!child->LastError().empty()) {
                    ARMBAT_LOG_ERROR("Armbat", "thread %u: %s", self,
                                        child->LastError().c_str());
                } else {
                    ARMBAT_LOG_INFO("Armbat", "thread %u: exited", self);
                }
                kernel->FinishThread();
                // The thread is gone: hand its exclusive-monitor slot back and
                // park the machine on the slot it ran on. The next thread that
                // takes this slot starts with that thread's translations, which
                // is what makes a short-lived worker cost milliseconds instead
                // of the time to translate everything it touches. The pool is
                // capped: a game that never reuses a slot must not keep every
                // dead thread's code cache resident forever.
                {
                    const std::uint32_t processor = child->ProcessorId();
                    if (const auto monitor = child->Settings().exclusive_monitor) {
                        monitor->ClearProcessor(processor);
                    }
                    {
                        const std::lock_guard lock(spawned_mutex);
                        for (auto it = spawned.begin(); it != spawned.end(); ++it) {
                            if (it->get() == child.get()) {
                                spawned.erase(it);
                                break;
                            }
                        }
                    }
                    {
                        const std::lock_guard lock(processor_mutex);
                        NoteProcessorReturned(processor);
                        free_processors.push_back(processor);
                        if (warm_machines.size() < kWarmMachineLimit &&
                            warm_machines.find(processor) == warm_machines.end()) {
                            warm_machines.emplace(processor, child);
                        }
                    }
                }
                // The thread may have called into the framework, which attaches
                // it to the Java runtime on first use.
                DetachHostThread();
            }).detach();
            return tid.get();
        });

        // Nothing runs yet: the machines the first burst of guest threads will
        // need are built now, not while a thread waits for one. The builder
        // keeps the pool stocked afterwards.
        PrewarmMachines();
        StartSpareBuilder();

        jni = std::make_unique<JniBridge>(*owner);
        std::string jni_error;
        if (!jni->Prepare(&jni_error)) {
            *error = "jni: " + jni_error;
            return false;
        }

        ARMBAT_LOG_INFO("Armbat", "arena: base=%p size=0x%llx heap=0x%08x",
                            static_cast<void*>(arena.Base()),
                            static_cast<unsigned long long>(arena.Size()), kHeapBase);
        // A fault report names the platform calls that led to it; the registry
        // that records them is the one the guest world dispatches through.
        SetDiagnosticRegistry(hle.get());
        // Off unless the agent asked for it before the world started; when off it
        // costs one property read. Started here, not in the constructor: the
        // channel reports on a world that exists.
        StartDebugServerIfEnabled(&arena, kernel.get());
        ready = true;

        // A guest call that never returns looks exactly like a healthy process
        // until the platform kills it, so say where it is every few seconds.
        std::thread([this] {
            int ticks = 0;
            unsigned long long last_dispatches = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                ++ticks;
                if (kernel != nullptr) {
                    kernel->DumpParkedFutexes();
                }
                std::string trail;
                const std::vector<std::string> calls = hle->RecentFunctions();
                const std::size_t begin = calls.size() > 40 ? calls.size() - 40 : 0;
                for (std::size_t i = begin; i < calls.size(); ++i) {
                    trail += calls[i];
                    trail += ' ';
                }
                // A process that is idle looks the same from here every five
                // seconds; only say so once a minute unless something happened.
                // The guest's own calls are what counts as something happening:
                // a guest that went quiet after init has stopped calling in,
                // while one still working keeps entering the kernel even when it
                // has nothing to say to the platform.
                const unsigned long long dispatches = kernel->Calls();
                const bool progressed = dispatches != last_dispatches;
                last_dispatches = dispatches;
                if (!progressed && ticks % 12 != 0) {
                    continue;
                }
                // The per-thread dumps are dozens of lines and, on a guest that
                // is clearly working, they say nothing new every five seconds.
                // They also cost logd budget: the container logs from the guest
                // process, so the guest app's own log lines get dropped once the
                // per-process quota is hit. Keep the full dump for quiet ticks
                // and for the once-a-minute tick.
                const bool verbose = !progressed || ticks % 12 == 0;
                ARMBAT_LOG_INFO("Armbat", "guest: calls=%llu syscall=%llu imports: %s",
                                    dispatches,
                                    static_cast<unsigned long long>(kernel->LastNumber()),
                                    trail.c_str());
                // The first quiet tick carries the paths the guest asked for
                // last: an init that stopped usually stopped on a file.
                if (!progressed) {
                    const std::string paths = kernel->RecentPaths();
                    if (!paths.empty()) {
                        ARMBAT_LOG_INFO("Armbat", "guest paths:%s",
                                            paths.c_str());
                    }
                }
                const std::string graphics = GraphicsCallSummary();
                if (!graphics.empty()) {
                    // The refused total rides on the same line: a draw the
                    // container dropped is indistinguishable from a draw the
                    // engine never issued once it reaches the counter.
                    ARMBAT_LOG_INFO("Armbat", "gfx counts: %s rejected=%llu",
                                        graphics.c_str(), static_cast<unsigned long long>(
                                                              GraphicsRejectedBuffers()));
                }
                // Frames without a new texture are worth one line: an engine
                // that draws and never uploads is usually waiting for content
                // the platform never delivered, and nothing else reports it.
                {
                    static std::uint32_t last_uploads = 0;
                    static std::uint32_t last_draws = 0;
                    static int quiet_ticks = 0;
                    static int reported_at = -1000;
                    const std::uint32_t uploads =
                        GraphicCallCount("glTexImage2D") +
                        GraphicCallCount("glCompressedTexImage2D") +
                        GraphicCallCount("glTexSubImage2D") +
                        GraphicCallCount("glCompressedTexSubImage2D");
                    const std::uint32_t draws = GraphicCallCount("glDrawElements") +
                                                GraphicCallCount("glDrawArrays");
                    // No "uploads != 0" guard: zero uploads for the whole life of
                    // the process is the worst case, not an exempt one.
                    if (uploads == last_uploads && draws != last_draws) {
                        ++quiet_ticks;
                    } else {
                        quiet_ticks = 0;
                    }
                    last_uploads = uploads;
                    last_draws = draws;
                    // Repeat at most once a minute: a screen that genuinely
                    // waits for a server would otherwise fill the log.
                    if (quiet_ticks >= 4 && quiet_ticks - reported_at >= 12) {
                        reported_at = quiet_ticks;
                        ARMBAT_LOG_WARN(
                            "Armbat",
                            "guest draws (draws=%u rejected=%llu) with no new texture for %d s: "
                            "either it waits on content the platform never delivered "
                            "or it draws a scene it already has",
                            draws,
                            static_cast<unsigned long long>(GraphicsRejectedBuffers()),
                            quiet_ticks * 5);
                    }
                }
                // A guest that opens sockets and never reads them is invisible
                // from the syscall counters: the connections stay open and the
                // close line never comes.
                kernel->NetTraceSummary();
                if (verbose) {
                    for (const std::string& tail : hle->ThreadTails(6)) {
                        ARMBAT_LOG_INFO("Armbat", "thread %s", tail.c_str());
                    }
                }
                const char* main_hle = machine->HleCallName();
                // Same duration rule as the per-thread dump: a host call that is
                // still running after seconds is the hang, and naming it without
                // the duration leaves "is this the hang or the frame after it".
                const std::uint64_t main_hle_ms = machine->HleCallMillis();
                char main_elapsed[40];
                main_elapsed[0] = '\0';
                if (main_hle != nullptr && main_hle_ms >= 1000) {
                    std::snprintf(main_elapsed, sizeof(main_elapsed), " (%.1fs%s)",
                                  static_cast<double>(main_hle_ms) / 1000.0,
                                  main_hle_ms >= 3000 ? ", slow" : "");
                }
                ARMBAT_LOG_INFO("Armbat",
                                    "guest pc=0x%08x hle=%s%s busy=%d halt=%s syscall=%u calls=%llu",
                                    machine->Reg(15),
                                    main_hle != nullptr ? main_hle : "-", main_elapsed,
                                    machine->Busy() ? 1 : 0,
                                    machine->LastHaltReasonName().c_str(), machine->LastSyscall(),
                                    static_cast<unsigned long long>(machine->SyscallCount()));
                if (machine->Busy()) {
                    // Same rule as a fault report: only words that sit behind a
                    // call are frames, so the line names the chain instead of
                    // every pointer the stack happens to hold.
                    const std::uint32_t sp = machine->Reg(13);
                    std::string frames;
                    int named = 0;
                    for (std::uint32_t address : machine->GuestReturnAddresses(sp, 0x1000)) {
                        frames += " " + armbat::DescribeGuestAddress(address);
                        if (++named == 16) {
                            break;
                        }
                    }
                    ARMBAT_LOG_INFO("Armbat", "main frames:%s",
                                        frames.c_str());
                }
                if (verbose) {
                    for (const std::string& location : GuestThreadLocations()) {
                        ARMBAT_LOG_INFO("Armbat", "guest %s", location.c_str());
                    }
                }
                RequestGuestSample();
                machine->SampleNow();
            }
        }).detach();

        // The guest ended its own process: a native archive's _exit(), an
        // Application.Quit() that goes all the way down, or abort() after a
        // runtime decided it could not go on. The platform's answer to a process
        // that is gone is to end the session, and this container cannot outlive
        // its guest world anyway -- the next launch starts from a fresh process.
        // Until that happens the window keeps asking the guest to paint, and a
        // frame from a torn-down runtime looks exactly like a slow load, so the
        // check runs on its own short tick rather than the watchdog's five
        // seconds.
        std::thread([this] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (kernel == nullptr || !kernel->ProcessExited()) {
                    continue;
                }
                const int signal = kernel->ExitSignal();
                if (signal != 0) {
                    ARMBAT_LOG_WARN("Armbat", "guest process: ended by signal %d", signal);
                } else {
                    ARMBAT_LOG_INFO("Armbat", "guest process: exited with code %d",
                                        kernel->ExitCode());
                }
                armbat::LogFlush();
                ::_exit(signal != 0 ? 128 + signal : kernel->ExitCode());
            }
        }).detach();
        return true;
    }

    // With the bionic runtime the guest owns its own stack frames from the boot
    // program onward, so a host-initiated call must never reset them: CallNested
    // runs on a nested JIT and leaves the boot frame intact.
    std::uint32_t Invoke(std::uint32_t function, std::initializer_list<std::uint32_t> args) {
        return InvokeOn(machine.get(), function, args);
    }

    // The same call on a named machine. Growing the context pool runs guest code
    // on the machine of the thread that asked for it, not the container's.
    std::uint32_t InvokeOn(A32Machine* on, std::uint32_t function,
                           std::initializer_list<std::uint32_t> args) {
        if (bionic) {
            return on->CallNested(function, args);
        }
        return on->CallFunction(function, args);
    }

    // A distinct exclusive-monitor slot per guest thread. Threads that exit hand
    // theirs back, so a game that re-creates workers does not exhaust them.
    std::uint32_t TakeProcessor() {
        const std::lock_guard lock(processor_mutex);
        if (!free_processors.empty()) {
            const std::uint32_t processor = free_processors.back();
            free_processors.pop_back();
            NoteProcessorTaken(processor);
            // A spare left the pool: let the builder refill it while this thread
            // is still translating. Notifying under the lock is what makes the
            // builder's predicate check and its wait a single step.
            processor_cv.notify_one();
            return processor;
        }
        const std::uint32_t processor = next_processor_id.fetch_add(1);
        if (processor >= A32Machine::Config::kProcessorLimit) {
            return A32Machine::Config::kProcessorLimit;
        }
        NoteProcessorTaken(processor);
        processor_cv.notify_one();
        return processor;
    }

    // Real guest threads whose only job is to lend their stack and their TLS
    // block to platform threads: an ART thread has both, but they are the
    // host's, and ARM code cannot use them. Created through bionic's own
    // pthread_create -- not through an import the loader might answer with the
    // platform table -- so what they own is what the guest's libc made.
    void StartGuestContexts() {
        if (context_count != 0) {
            return;
        }
        std::string error;
        const std::uint32_t base = dynamic->OpenEmbedded(
            guest_attach::kAttachImage, sizeof(guest_attach::kAttachImage), "libarmbat_attach.so",
            &error);
        if (base == 0) {
            ARMBAT_LOG_ERROR("Armbat", "contexts: %s", error.c_str());
            return;
        }
        const std::uint32_t lender = dynamic->Resolve("armbat_lender");
        const std::uint32_t libc = bionic->Dlopen("libc.so", 2 /*RTLD_NOW*/);
        const std::uint32_t create =
            libc != 0 ? bionic->Dlsym(libc, "pthread_create") : 0;
        const std::uint32_t attr_init =
            libc != 0 ? bionic->Dlsym(libc, "pthread_attr_init") : 0;
        const std::uint32_t attr_setstack =
            libc != 0 ? bionic->Dlsym(libc, "pthread_attr_setstacksize") : 0;
        if (lender == 0 || create == 0) {
            ARMBAT_LOG_ERROR("Armbat",
                                "contexts: lender=0x%08x pthread_create=0x%08x", lender, create);
            return;
        }
        if (!arena.Map(kWorkerJobsAddr, 0x1000)) {
            ARMBAT_LOG_ERROR("Armbat", "contexts: cannot map the slots");
            return;
        }
        // The whole page, not just boot's slots: a stale `ready` in a slot growth
        // reaches later would hand out a context no lender published.
        std::memset(arena.Ptr(kWorkerJobsAddr), 0, 0x1000);
        // A platform thread that reaches a native method has the stack the
        // platform gave it, and for the thread the framework runs the
        // application on that is eight megabytes. A lender created with bionic's
        // default got one, so code that runs deep on that thread -- reading a
        // bundle walks a long chain of frames -- came within a few pages of the
        // bottom of a stack a phone never comes close to using, and nothing
        // enforced the guard page under it either: the overflow went into the
        // stack of the thread mapped below instead of stopping the thread that
        // was wrong. The contexts exist to stand in for platform threads, so
        // they ask bionic for their stacks too.
        constexpr std::uint32_t kLenderStackSize = 8u * 1024u * 1024u;
        const std::uint32_t attr_address = kWorkerJobsAddr + 0x1000;
        std::uint32_t attr = 0;
        if (attr_init != 0 && attr_setstack != 0 && arena.Map(attr_address, 0x1000)) {
            std::memset(arena.Ptr(attr_address), 0, 0x1000);
            Invoke(attr_init, {attr_address});
            const std::int32_t sized = static_cast<std::int32_t>(
                Invoke(attr_setstack, {attr_address, kLenderStackSize}));
            if (sized == 0) {
                attr = attr_address;
            } else {
                ARMBAT_LOG_WARN("Armbat", "contexts: bionic refused a %u MiB stack, %d",
                                    kLenderStackSize >> 20, sized);
            }
        }
        if (attr == 0) {
            ARMBAT_LOG_WARN("Armbat", "contexts: lending bionic's default thread stack");
        }
        // Growth creates lenders the way boot does, so a slot's stack never
        // depends on when it appeared. The attribute block stays on its page: a
        // bionic pthread_attr_t owns nothing that destroying it would free.
        lender_entry = lender;
        lender_create = create;
        lender_attr = attr;
        contexts_addr = kWorkerJobsAddr;
        {
            const std::lock_guard lock(context_mutex);
            growing = true;
        }
        SpawnLenders(machine.get(), kWorkerSlots, kLenderReadyWait);
        // Threads that took slots while boot waited never claimed growth, so boot
        // tops the pool up itself; this also ends its claim.
        GrowContexts(machine.get());
        ARMBAT_LOG_INFO("Armbat", "contexts: %d guest threads at 0x%08x, up to %u",
                            context_count.load(), contexts_addr, kWorkerSlotLimit);
    }

    // A quarter of the pool kept free, so growth is under way before a burst
    // takes the last slot.
    std::size_t WorkerSlotFloor() const {
        return std::max<std::size_t>(
            kWorkerSlotFloorMin,
            static_cast<std::size_t>(context_count.load(std::memory_order_relaxed)) / 4);
    }

    // Moves every lender that has reported ready into the pool, including one
    // that missed its round's deadline. Caller holds context_mutex.
    void AdoptReadyLenders() {
        auto* contexts = reinterpret_cast<WorkerContext*>(arena.Ptr(kWorkerJobsAddr));
        int adopted = 0;
        for (int i = 0; i < slots_created; ++i) {
            if (slot_adopted[i] || __atomic_load_n(&contexts[i].ready, __ATOMIC_ACQUIRE) == 0) {
                continue;
            }
            g_lender_tid[i].store(contexts[i].tid, std::memory_order_release);
            slot_adopted[i] = true;
            free_contexts.push_back(i);
            ++adopted;
        }
        if (adopted != 0) {
            context_count.fetch_add(adopted, std::memory_order_relaxed);
            context_cv.notify_all();
        }
    }

    // Creates up to `count` lenders in slots no lender has had, by calling
    // bionic's pthread_create on `on`: the container's machine at boot, the
    // borrower's for growth. Waits up to `wait` for them and answers how many
    // joined the pool. Only the thread that set `growing` calls this.
    int SpawnLenders(A32Machine* on, std::uint32_t count, std::chrono::milliseconds wait) {
        int first = 0;
        {
            const std::lock_guard lock(context_mutex);
            first = slots_created;
        }
        const int end = static_cast<int>(
            std::min<std::uint32_t>(static_cast<std::uint32_t>(first) + count, kWorkerSlotLimit));
        const std::uint32_t thread_ids = kWorkerJobsAddr + kWorkerThreadIds;
        int created = first;
        while (created < end) {
            const auto slot = static_cast<std::uint32_t>(created);
            const std::uint32_t context =
                kWorkerJobsAddr + slot * static_cast<std::uint32_t>(sizeof(WorkerContext));
            const std::uint32_t answer = InvokeOn(
                on, lender_create, {thread_ids + slot * 4, lender_attr, lender_entry, context});
            if (static_cast<std::int32_t>(answer) != 0) {
                ARMBAT_LOG_ERROR("Armbat", "contexts: pthread_create failed, %d",
                                    static_cast<int>(answer));
                break;
            }
            ++created;
            const std::lock_guard lock(context_mutex);
            // The slot has a lender now, ready or not, so it is never reused:
            // a late lender still writes its context when it starts.
            slots_created = created;
            AdoptReadyLenders();
        }
        const auto deadline = std::chrono::steady_clock::now() + wait;
        std::unique_lock lock(context_mutex);
        for (;;) {
            AdoptReadyLenders();
            const bool all = std::all_of(slot_adopted.begin() + first,
                                         slot_adopted.begin() + created,
                                         [](bool adopted) { return adopted; });
            if (all || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
        }
        return static_cast<int>(std::count(slot_adopted.begin() + first,
                                           slot_adopted.begin() + created, true));
    }

    // Grows the pool until a quarter is free again. Lenders are created on `on`,
    // boot's machine or the one a borrower has just attached, since only a
    // guest thread can create one. Called by the thread that set `growing`; a
    // round that adds nothing ends it.
    void GrowContexts(A32Machine* on) {
        const auto started = std::chrono::steady_clock::now();
        const int before = context_count.load(std::memory_order_relaxed);
        bool stalled = false;
        for (;;) {
            std::uint32_t step = 0;
            {
                const std::lock_guard lock(context_mutex);
                AdoptReadyLenders();
                // Stopping and clearing `growing` share one lock, so a thread that
                // drains the pool after this claims the next round itself.
                if (stalled || free_contexts.size() >= WorkerSlotFloor() ||
                    slots_created >= static_cast<int>(kWorkerSlotLimit)) {
                    growing = false;
                    break;
                }
                step = std::max<std::uint32_t>(kWorkerSlotStepMin,
                                               static_cast<std::uint32_t>(slots_created));
            }
            stalled = SpawnLenders(on, step, kWorkerSlotWait) == 0;
        }
        context_cv.notify_all();
        const int now = context_count.load(std::memory_order_relaxed);
        if (now != before) {
            ARMBAT_LOG_INFO("Armbat", "contexts: grew to %d in %lld ms", now,
                                static_cast<long long>(
                                    std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - started)
                                        .count()));
        }
    }

    // A machine that is built while the guest waits is tens of milliseconds of
    // latency: the Jit allocates its 128 MiB code cache and its tables. Platform
    // threads attach and detach for every native call, and the engine creates a
    // worker per bundle, so the cost lands exactly where the guest measures time.
    // The slots are numbered in advance anyway, so the next few machines are
    // built at startup and parked where a recycled one is looked for.
    void PrewarmMachines() {
        // Three machines are what the guest needs to get moving; the rest of the
        // pool is filled by SpareBuilderLoop while the guest boots. Building more
        // than this here was measured: sixteen machines up front cost 67 ms of
        // wall time on the main thread and saved two builds later, so the pool
        // floor (kSpareTarget) is where a bigger pool belongs, not here.
        constexpr std::uint32_t kPrewarm = 3;
        std::vector<std::uint32_t> processors;
        {
            const std::lock_guard lock(processor_mutex);
            for (std::uint32_t i = 0; i < kPrewarm; ++i) {
                if (warm_machines.size() + processors.size() >= kWarmMachineLimit) {
                    break;
                }
                const std::uint32_t processor = next_processor_id.fetch_add(1);
                if (processor >= A32Machine::Config::kProcessorLimit) {
                    break;
                }
                processors.push_back(processor);
            }
        }
        std::vector<std::shared_ptr<A32Machine>> built;
        built.reserve(processors.size());
        for (const std::uint32_t processor : processors) {
            A32Machine::Config config = machine->Settings();
            config.processor_id = processor;
            auto spare = std::make_shared<A32Machine>(arena, config);
            spare->SetTickBudget(kUnlimitedTicks);
            built.push_back(std::move(spare));
        }
        const std::lock_guard lock(processor_mutex);
        for (std::size_t i = 0; i < processors.size(); ++i) {
            free_processors.push_back(processors[i]);
            warm_machines.emplace(processors[i], std::move(built[i]));
        }
    }

    // Keeps the spare machines coming while the guest runs. A machine is a 128
    // MiB code cache and its tables; building it on the thread-start path is
    // what made a burst of guest threads pay tens of milliseconds each.
    void StartSpareBuilder() {
        if (spare_builder.joinable()) {
            return;
        }
        spare_stop.store(false, std::memory_order_relaxed);
        spare_builder = std::thread([this] { SpareBuilderLoop(); });
    }

    void StopSpareBuilder() {
        {
            // Set under the lock the builder waits on, so the wakeup cannot be
            // lost between its predicate check and its wait.
            const std::lock_guard lock(processor_mutex);
            spare_stop.store(true, std::memory_order_relaxed);
        }
        processor_cv.notify_all();
        if (spare_builder.joinable()) {
            spare_builder.join();
        }
    }

    void SpareBuilderLoop() {
        std::unique_lock lock(processor_mutex);
        while (!spare_stop.load(std::memory_order_relaxed)) {
            if (warm_machines.size() >= kSpareTarget ||
                next_processor_id.load(std::memory_order_relaxed) >=
                    A32Machine::Config::kProcessorLimit) {
                // The pool is stocked: sleep until a thread takes one. The
                // timeout only covers a wakeup that never came; a poll would
                // keep a core out of idle for the whole session.
                processor_cv.wait_for(lock, std::chrono::milliseconds(250));
                continue;
            }
            // The id is reserved under the lock, so the slot a spare belongs to
            // is decided before the machine is built; a spare that is never used
            // only keeps its slot, it cannot be handed out twice.
            const std::uint32_t processor = next_processor_id.fetch_add(1);
            lock.unlock();
            A32Machine::Config config = machine->Settings();
            config.processor_id = processor;
            auto spare = std::make_shared<A32Machine>(arena, config);
            spare->SetTickBudget(kUnlimitedTicks);
            lock.lock();
            if (spare_stop.load(std::memory_order_relaxed)) {
                break;
            }
            free_processors.push_back(processor);
            warm_machines.emplace(processor, std::move(spare));
        }
    }

    // A machine for a platform thread, built on a lent context. Its own machine
    // is what keeps two platform threads from re-entering one, and the lent
    // stack and TLS are what make its ARM frames legal.
    A32Machine* AttachMachine(std::uint32_t tls, std::uint32_t sp) {
        // TakeProcessor answers the limit itself when every slot is in use, and
        // the exclusive monitor indexes its arrays by this id: a machine built on
        // that answer would write past the end of them instead of refusing the
        // call. A platform thread that cannot get a slot is reported, not run.
        const std::uint32_t processor = TakeProcessor();
        if (processor >= A32Machine::Config::kProcessorLimit) {
            ARMBAT_LOG_ERROR("Armbat", "contexts: no exclusive-monitor slot for tid=%d",
                                ::gettid());
            return nullptr;
        }
        A32Machine::Config config = machine->Settings();
        config.processor_id = processor;
        // The wakeup signal is per host thread: an attached platform thread
        // inherits whatever mask it was created with, and a thread on which it
        // stays blocked cannot be interrupted out of a blocking syscall.
        UnblockGuestSignalWakeup();
        std::shared_ptr<A32Machine> attached_machine;
        {
            const std::lock_guard lock(processor_mutex);
            if (const auto warm = warm_machines.find(processor); warm != warm_machines.end()) {
                attached_machine = warm->second;
                warm_machines.erase(warm);
            }
        }
        if (attached_machine != nullptr) {
            // Same slot, same libraries: the translations the last thread on it
            // left behind are the ones this call is about to need.
            attached_machine->ResetForThread();
        } else {
            // A miss is the number the pool is judged by, and it is rare enough
            // to name: a run that builds nothing on this path means the spares
            // arrived before the guest asked.
            ARMBAT_LOG_INFO("Armbat", "machine: built for slot %u (pool miss)", processor);
            attached_machine = std::make_shared<A32Machine>(arena, config);
        }
        attached_machine->SetTickBudget(kUnlimitedTicks);
        attached_machine->CopySvcHandlersFrom(*machine);
        attached_machine->CopySafePointHandlerFrom(*machine);
        attached_machine->SetReturnTrap(machine->ReturnTrap());
        attached_machine->SetTlsBase(tls);
        attached_machine->SetSp(sp);
        A32Machine* result = attached_machine.get();
        // The watchdog reports what a parked guest thread was doing; a machine
        // that a platform thread runs is one of those threads for the duration of
        // the call, and ReleaseContext unregisters it when the call returns.
        RegisterLiveGuestThread(*result);
        {
            const std::lock_guard lock(context_mutex);
            attached.push_back(std::move(attached_machine));
        }
        return result;
    }

    // The machine this platform thread runs guest code on: a context of its own,
    // built on the stack and TLS of a parked guest thread. Null when every
    // context is taken, which the caller reports instead of running the call on
    // a machine another thread is using.
    A32Machine* AttachHere(int* slot) {
        *slot = -1;
        int index = -1;
        bool grow = false;
        {
            std::unique_lock lock(context_mutex);
            if (slots_created == 0) {
                return nullptr;  // no pool: boot has not created a lender
            }
            if (free_contexts.empty()) {
                AdoptReadyLenders();  // including lenders that missed their wait
            }
            // A burst, or boot itself, can leave no slot free while lenders are
            // being added: wait for them rather than hand the guest a null JNIEnv.
            context_cv.wait_for(lock, kWorkerSlotWait,
                                [this] { return !free_contexts.empty() || !growing; });
            if (!free_contexts.empty()) {
                index = free_contexts.back();
                free_contexts.pop_back();
                // Claimed under the lock that saw the pool low, so the next thread
                // to find it empty waits for this growth instead of being refused.
                if (!growing && free_contexts.size() < WorkerSlotFloor() &&
                    slots_created < static_cast<int>(kWorkerSlotLimit)) {
                    growing = true;
                    grow = true;
                }
            }
        }
        if (index < 0) {
            ARMBAT_LOG_ERROR("Armbat",
                                "contexts: tid=%d needs one and all %d are taken", ::gettid(),
                                context_count.load(std::memory_order_relaxed));
            return nullptr;
        }
        const auto* contexts = reinterpret_cast<const WorkerContext*>(arena.Ptr(contexts_addr));
        const WorkerContext& context = contexts[index];
        // Published before the machine exists: from here on, this thread is the
        // one a signal addressed to the lender has to reach.
        g_borrower_guest_depth[index].store(0, std::memory_order_release);
        g_borrower_tid[index].store(static_cast<std::uint32_t>(::gettid()),
                                    std::memory_order_release);
        A32Machine* attached_machine = AttachMachine(context.tls, context.sp);
        if (attached_machine == nullptr) {
            g_borrower_tid[index].store(0, std::memory_order_release);
            {
                const std::lock_guard lock(context_mutex);
                free_contexts.push_back(index);
                // No machine to grow from: hand the claim back.
                if (grow) {
                    growing = false;
                }
            }
            context_cv.notify_all();
            return nullptr;
        }
        // This thread runs guest code from here on, so a host signal has to find
        // its register file: the machine is thread-local for exactly that, and a
        // platform thread that never says which machine it borrowed reports a
        // crash with no guest state at all.
        SetCrashMachine(attached_machine);
        *slot = index;
        ARMBAT_LOG_INFO("Armbat",
                            "contexts: tid=%d took slot %d tls=0x%08x sp=0x%08x", ::gettid(),
                            index, context.tls, context.sp);
        if (grow) {
            GrowContexts(attached_machine);
        }
        return attached_machine;
    }

    // The guest context the calling platform thread borrows (RunOnGuestThread).
    // Null when none is free.
    A32Machine* BorrowedMachine(int* slot_out = nullptr);

    // The machine guest code started on the calling thread runs on: the one the
    // thread is inside now, else the context it borrows, where its JNI_OnLoad
    // and native calls run too. Never the main machine from another thread: it
    // is the main thread's, which may be inside a callback on it.
    A32Machine* MachineHere() {
        A32Machine* const current = CurrentGuestMachine();
        return current != nullptr ? current : BorrowedMachine();
    }

    // A platform thread that exits gives its context back. The machine goes back
    // to the slot it ran on, translations included: ART attaches a thread for
    // every native call, so rebuilding the machine here means rebuilding it again
    // a moment later.
    void ReleaseContext(int index, A32Machine* attached_machine) {
        SetCrashMachine(nullptr);
        armbat::UnregisterLiveGuestThread(*attached_machine);
        const std::uint32_t processor = attached_machine->ProcessorId();
        if (const auto monitor = attached_machine->Settings().exclusive_monitor) {
            monitor->ClearProcessor(processor);
        }
        std::shared_ptr<A32Machine> parked;
        {
            const std::lock_guard lock(context_mutex);
            for (auto it = attached.begin(); it != attached.end(); ++it) {
                if (it->get() == attached_machine) {
                    parked = std::move(*it);
                    attached.erase(it);
                    break;
                }
            }
            if (index >= 0 && index < static_cast<int>(kWorkerSlotLimit) && slot_adopted[index]) {
                // Cleared before the slot is free: once another thread owns the
                // context, a signal for the lender must not reach this one.
                g_borrower_tid[index].store(0, std::memory_order_release);
                free_contexts.push_back(index);
            }
        }
        context_cv.notify_one();
        {
            const std::lock_guard lock(processor_mutex);
            if (processor < A32Machine::Config::kProcessorLimit) {
                NoteProcessorReturned(processor);
                free_processors.push_back(processor);
                // Platform threads attach for every native call, so a machine
                // destroyed here is a machine built again a moment later. It goes
                // back to the slot it ran on, with its translations, like a guest
                // thread's machine does.
                if (parked != nullptr && warm_machines.size() < kWarmMachineLimit &&
                    warm_machines.find(processor) == warm_machines.end()) {
                    warm_machines.emplace(processor, std::move(parked));
                }
            }
        }
    }

    bool StartBionic(const std::string& cache_dir, std::uint32_t target_sdk, std::string* error) {
        if (bionic) {
            // A previous attempt may have built the sysroot and mapped the linker
            // without reaching the handshake. Retrying the whole world from a
            // half-initialized arena cannot work, so report the stale failure.
            if (!bionic->Booted()) {
                *error = "bionic boot did not complete";
                return false;
            }
            return true;
        }
        sysroot = std::make_unique<GuestSysroot>(GuestSysroot::DefaultDirectory(cache_dir));
        if (!sysroot->Materialize(error)) {
            return false;
        }

        armbat_root = cache_dir + "/armbat";
        app_lib_dir = armbat_root + "/app-libs";
        std::error_code library_error;
        std::filesystem::create_directories(app_lib_dir, library_error);
        // The guest asks the kernel what CPU it runs on, and the host's answers
        // describe an AArch64 core: a different architecture, the ARMv8 crypto
        // extensions and 32 advanced SIMD registers. An ARMv7 library that reads
        // them either refuses to start (Unity's loader requires the "neon" token
        // and HWCAP bit) or picks a vector path from a feature list the JIT does
        // not implement. The two files below describe the emulated core instead,
        // and are mapped over the kernel's own paths by the path mapper below.
        const int cores =
            std::clamp(static_cast<int>(std::thread::hardware_concurrency()), 1, 8);
        const std::string cpu_info_path = cache_dir + "/cpuinfo";
        const std::string proc_stat_path = cache_dir + "/proc-stat";
        const std::string cpu_topology_path = cache_dir + "/cpu-topology";
        const std::string property_area_path = cache_dir + "/guest-properties";
        if (!WriteTextFile(cpu_info_path, GuestCpuInfo(cores)) ||
            !WriteTextFile(proc_stat_path, GuestProcStat(cores)) ||
            !WriteTextFile(cpu_topology_path, "0-" + std::to_string(cores - 1) + "\n") ||
            !WriteGuestPropertyArea(property_area_path)) {
            *error = "cannot write the guest device description";
            return false;
        }
        kernel->SetPropertyArea(property_area_path);
        // The application's data directory. A guest that keeps its settings or
        // its saves writes to /data/data/<package>; the container answers that
        // path from the tree the shell chose instead of the real one, which it
        // cannot write. The shell points it at the guest's folder on the shared
        // storage; a caller that sets nothing (the headless selftest) gets the
        // container's private directory.
        if (data_root.empty()) {
            data_root = std::filesystem::path(cache_dir).parent_path().string() + "/files/guest";
        }
        std::error_code directory_error;
        std::filesystem::create_directories(data_root, directory_error);
        // The standard subdirectories exist on a device before an application
        // starts, and code that writes straight into one of them does not create
        // it first.
        for (const char* name : {"files", "cache", "obb", "shared_prefs", "databases"}) {
            std::filesystem::create_directories(data_root + "/" + name, directory_error);
        }
        // The real data directory the platform gave this process. An application's
        // Java code and its native code meet in the middle of a guest: Java reads
        // the paths the framework answers and hands them to native code, so those
        // absolute host paths arrive here as guest paths. They are already where
        // the file belongs; mapping them again would nest the guest tree inside
        // itself and put every save one directory deeper than its reader.
        const std::string app_dir = std::filesystem::path(cache_dir).parent_path().string();
        const std::string host_data_dir = app_dir + "/";
        // The platform has two spellings for this directory -- /data/user/0/<name>
        // and /data/data/<name> -- and a guest library may rewrite one into the
        // other before it opens a file the framework handed it; Unity does that
        // with its own archive path. The second spelling has to reach the
        // container's real files too, or the archive is invisible to the guest.
        // Only paths that exist there are answered that way: a guest's own
        // saves and settings keep landing in its tree under data_root.
        const std::string data_alias =
            "/data/data/" + std::filesystem::path(app_dir).filename().string() + "/";
        const std::string guest_package = package_name;
        const std::string guest_obb_root = obb_root;
        // The guest's /sdcard/Android/data/<package> is the external tree, not
        // its private /data/data/<package>: the platform keeps them apart and
        // applications rely on it.
        const std::string guest_external_root = external_root.empty() ? data_root : external_root;
        // The folder the guest's own /sdcard names.
        const std::string guest_shared_root = shared_root;
        const SharedStorageMap shared_storage{guest_shared_root, guest_external_root,
                                              guest_obb_root, guest_package};
        // <data dir>/lib in every spelling, built once: the mapper runs for
        // every path the guest names. The first two are the container's, the
        // next two the archive's own, and the last is what GuestDex turns the
        // archive's own into in its Java code.
        const std::array<std::string, 5> lib_links{
            host_data_dir + "lib", data_alias + "lib", "/data/data/" + guest_package + "/lib",
            "/data/user/0/" + guest_package + "/lib", data_root + "/lib"};
        kernel->SetPathMapper([this, host_data_dir, data_alias, lib_links, cache_dir,
                               cpu_info_path, proc_stat_path, cpu_topology_path,
                               property_area_path, guest_package,
                               shared_storage, cpu_max_freq = SnapshotCpuMaxFreq(cache_dir, cores)](
                                   const std::string& path, int directory) -> std::string {
            // A library name resolved through the guest's class loader lands in
            // the container's stand-in directory, whose files are 64-bit: a
            // guest that resolves a name itself and hands the path to its own
            // loader must get the armv7 library it actually is.
            const std::string stub_root = cache_dir + "/native-stubs/";
            if (path.compare(0, stub_root.size(), stub_root) == 0) {
                const std::string rest = path.substr(stub_root.size());
                const std::size_t slash = rest.find('/');
                return app_lib_dir + "/" +
                       (slash == std::string::npos ? rest : rest.substr(slash + 1));
            }
            // The platform links lib in a 32-bit application's data directory
            // to its native libraries, and older Unity players load libmono and
            // libunity from ApplicationInfo.dataDir + "/lib". Every guest is a
            // 32-bit application, but the data directory it is handed is the
            // container's, which has no such link because the container is
            // 64-bit. In any spelling, that lib is the archive's libraries.
            for (const std::string& link : lib_links) {
                if (path.compare(0, link.size(), link) == 0 &&
                    (path.size() == link.size() || path[link.size()] == '/')) {
                    return app_lib_dir + path.substr(link.size());
                }
            }
            if (path.compare(0, host_data_dir.size(), host_data_dir) == 0) {
                return path;
            }
            if (path.compare(0, data_alias.size(), data_alias) == 0) {
                std::string real = host_data_dir + path.substr(data_alias.size());
                std::error_code missing;
                if (std::filesystem::exists(real, missing)) {
                    return real;
                }
            }
            // The CPU the JIT emulates, not the one under the phone's heatsink.
            if (path == "/proc/cpuinfo") {
                return cpu_info_path;
            }
            // The same device in the shape the collector reads its processor
            // count from.
            if (path == "/proc/stat") {
                return proc_stat_path;
            }
            if (path == "/dev/__properties__") {
                return property_area_path;
            }
            for (const std::string_view topology : {"/sys/devices/system/cpu/present",
                                                    "/sys/devices/system/cpu/possible",
                                                    "/sys/devices/system/cpu/online"}) {
                if (path == topology) {
                    return cpu_topology_path;
                }
            }
            // Only look up a relative name when we have its actual directory.
            // An unrelated file with the same basename keeps its host semantics.
            if (!cpu_max_freq.empty() && (directory >= 0 || path.starts_with('/')) &&
                (path == "cpuinfo_max_freq" || path.ends_with("/cpuinfo_max_freq"))) {
                struct stat info {};
                if (::fstatat(directory, path.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0) {
                    const auto limit = cpu_max_freq.find({info.st_dev, info.st_ino});
                    if (limit != cpu_max_freq.end()) {
                        return limit->second;
                    }
                }
            }
            if (const auto host = sysroot->HostPath(path)) {
                return *host;
            }
            // The guest's /armbat tree, one host directory: the class loader
            // library path and LD_LIBRARY_PATH both name it, and the linker
            // resolves those through realpath(), which needs every component of
            // the path -- including the parent directory -- to exist.
            if (path == "/armbat") {
                return armbat_root;
            }
            constexpr std::string_view prefix = "/armbat/";
            if (path.compare(0, prefix.size(), prefix) == 0) {
                return armbat_root + "/" + path.substr(prefix.size());
            }
            // An installed application keeps its native libraries in a
            // versioned directory of /data/app, and that is the path the
            // framework reports and a guest hands to its own loader. The
            // container's libraries are one directory, so anything under the
            // application's installed-lib path is that same file.
            const std::string install_prefix = "/data/app/" + guest_package + "-";
            if (path.compare(0, install_prefix.size(), install_prefix) == 0) {
                const std::string rest = path.substr(install_prefix.size());
                // The installed code path, /data/app/<package>-<version>/base.apk.
                // The container reports the archive's own path, and an
                // application that derives this one from the installed layout
                // still has to reach the archive: no such file exists on the
                // host, and a missing code path is a state no installed
                // application is in.
                if (rest.size() > 9 && rest.compare(rest.size() - 9, 9, "/base.apk") == 0 &&
                    apk != nullptr) {
                    return apk->Path();
                }
                const std::size_t library = rest.find("/lib/");
                if (library != std::string::npos) {
                    // Both the directory the framework reports and a file
                    // inside it: the container keeps those files in one
                    // directory, so the directory is that directory and a name
                    // below it is that file.
                    const std::string after = rest.substr(library + 5);
                    const std::size_t name = after.find('/');
                    if (name == std::string::npos) {
                        return app_lib_dir;
                    }
                    return app_lib_dir + after.substr(name);
                }
            }
            for (const std::string_view data_prefix : {"/data/data/", "/data/user/0/"}) {
                if (path.compare(0, data_prefix.size(), data_prefix) == 0) {
                    const std::string rest = path.substr(data_prefix.size());
                    const std::size_t slash = rest.find('/');
                    return data_root +
                           (slash == std::string::npos ? std::string() : rest.substr(slash));
                }
            }
            // A guest's shared storage is the container's own folder inside the
            // device's: that is the root its Java half is told it has (see
            // GuestEnvironment), and its native half names the same files
            // through /sdcard, so both spellings have to end up in one tree. The
            // two Android/<kind>/<package> trees belong to the one application
            // that is running, so they land in its own folders there.
            //
            // A path that already points inside the tree is left alone: the
            // framework hands its Java half absolute host paths, and mapping
            // those again would nest the guest's tree inside itself.
            return MapSharedStoragePath(path, shared_storage);
        });
        if (apk != nullptr && !apk->Path().empty() && arena.Map(kApkMapAddr, kApkMapSize)) {
            void* const page = arena.Ptr(kApkMapAddr);
            std::memset(page, 0, kApkMapSize);
            const int apk_fd = ::open(apk->Path().c_str(), O_RDONLY | O_CLOEXEC);
            if (apk_fd >= 0) {
                ssize_t count = 0;
                do {
                    count = ::pread(apk_fd, page, kApkMapSize, 0);
                } while (count < 0 && errno == EINTR);
                ::close(apk_fd);
            }
            if (arena.Protect(kApkMapAddr, kApkMapSize, PROT_READ)) {
                kernel->SetApkMapping(kApkMapAddr, kApkMapAddr + kApkMapSize, apk->Path());
            }
        }
        if (apk != nullptr) {
            for (const GuestApk::Entry& entry : apk->Entries()) {
                if (!IsClassesDexName(entry.name)) {
                    continue;
                }
                std::vector<std::uint8_t> bytes;
                std::string dex_error;
                if (!apk->Read(entry.name, &bytes, &dex_error) || bytes.empty()) {
                    *error = "cannot read " + entry.name + ": " + dex_error;
                    return false;
                }
                if (bytes.size() > std::numeric_limits<std::uint32_t>::max()) {
                    *error = entry.name + " is too large to map";
                    return false;
                }
                const std::uint32_t mapped =
                    kernel->Memory().Anonymous(static_cast<std::uint32_t>(bytes.size()));
                if (mapped == 0) {
                    *error = "cannot map " + entry.name;
                    return false;
                }
                const std::uint64_t mapped_size =
                    (static_cast<std::uint64_t>(bytes.size()) + 0xfffULL) & ~0xfffULL;
                std::memcpy(arena.Ptr(mapped), bytes.data(), bytes.size());
                if (!arena.Protect(mapped, mapped_size, PROT_READ)) {
                    *error = "cannot protect " + entry.name;
                    return false;
                }
                const std::vector<std::uint8_t> oat = BuildOatElf(apk->Path(), bytes);
                const std::uint32_t oat_mapped =
                    kernel->Memory().Anonymous(static_cast<std::uint32_t>(oat.size()));
                if (oat_mapped == 0) {
                    *error = "cannot map OAT for " + entry.name;
                    return false;
                }
                const std::uint64_t oat_mapped_size =
                    (static_cast<std::uint64_t>(oat.size()) + 0xfffULL) & ~0xfffULL;
                std::memcpy(arena.Ptr(oat_mapped), oat.data(), oat.size());
                if (!arena.Protect(oat_mapped, oat_mapped_size, PROT_READ)) {
                    *error = "cannot protect OAT for " + entry.name;
                    return false;
                }
                kernel->AddNamedMapping(oat_mapped,
                                        oat_mapped + static_cast<std::uint32_t>(oat_mapped_size),
                                        "r--p", "/memfd:/base.odex (deleted)");
                kernel->AddNamedMapping(mapped, mapped + static_cast<std::uint32_t>(mapped_size),
                                        "r--p", "/memfd:apk@" + entry.name + " (deleted)");
            }
        }
        bionic = std::make_unique<BionicBoot>(*machine, arena);
        kernel->SetExecutablePath("/system/bin/armbat_boot");
        kernel->SetBootReadyHandler([this](std::uint32_t api) { bionic->OnReady(api); });
        const auto started = std::chrono::steady_clock::now();
        auto stamp = [&started](const char* what) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started);
            ARMBAT_LOG_INFO("Armbat", "startup: %s at %lld ms", what,
                                static_cast<long long>(elapsed.count()));
        };
        if (!bionic->Boot(error)) {
            return false;
        }
        stamp("boot");
        // A real device tells the process's linker which SDK the application
        // targets (the framework calls this on startup). Without it the linker
        // assumes its own API level and switches off every legacy behaviour:
        // it rejects ARMv5-era libraries with text relocations, and it stops
        // repairing DT_NEEDED entries that name an absolute path instead of a
        // soname.
        //
        // Stop at the newest pre-M level. From 23 on the linker refuses any
        // image whose segments it has to relocate (a non-PIC ARMv5 build puts
        // tens of thousands of R_ARM_RELATIVE entries into .text) because
        // rewriting a page the CPU executes defeats W^X on a real device. The
        // arena executes no guest bytes -- Dynarmic interprets them -- so that
        // ban protects nothing here, it only makes archives that every pre-M
        // device ran unloadable. Staying below 23 also keeps the legacy
        // DT_NEEDED and DT_SONAME repairs that such archives depend on. The
        // value must be final before the first guest dlopen: the linker reopens
        // a library whose stored SDK differs from the current one.
        bionic->SetTargetSdk(std::min<std::uint32_t>(target_sdk, 22));
        // The platform libraries are not the device's: they are trampolines into
        // this table. Register the API implementations before the linker starts
        // resolving the application's imports through them.
        SetGuestHeap(heap.get());
        SetGuestMemory(&kernel->Memory());
		SetGuestKernel(kernel.get());
        // A JNI array larger than the HLE data strip -- a whole 4K screen -- is
        // handed to the guest from the mmap window instead.
        hle->SetGuestMemory(&kernel->Memory());
        RegisterAndroidFunctions(*hle);
        stamp("android");
        RegisterGlesFunctions(*hle);
        stamp("gles");
        // The table was empty when the registry prepared before the boot, so the
        // stubs eglGetProcAddress hands out have to be written now that it is not.
        if (!hle->Prepare(error)) {
            return false;
        }
        stamp("stubs");
        // A native reached from a platform thread has nowhere to run until these
        // exist, and the archive reaches one as soon as it initializes.
        StartGuestContexts();
        stamp("contexts");
        return true;
    }

    GuestArena arena{GuestArena::kDefaultSize};
    std::unique_ptr<A32Machine> machine;
    std::unique_ptr<GuestHeap> heap;
    std::unique_ptr<HleRegistry> hle;
    std::unique_ptr<Elf32Loader> loader;
    std::unique_ptr<DynamicLoader> dynamic;
    std::unique_ptr<GuestApk> apk;
    GuestContainer* owner = nullptr;
    std::unique_ptr<GuestKernel> kernel;
    std::unique_ptr<JniBridge> jni;
    std::unique_ptr<GuestSysroot> sysroot;
    std::unique_ptr<BionicBoot> bionic;
    // The host directory behind the guest's /armbat: its libraries and nothing
    // else, so the guest tree is the only thing the link path reveals.
    std::string armbat_root;
    std::string app_lib_dir;
    // Libraries exporting JNI_OnLoad, in load order, waiting for the guest's
    // Java side to load them. The file name is what System.loadLibrary asks
    // for; the soname is what the image calls itself and the two differ (the
    // archive's libunity.so names itself libunity_proxy.so).
    std::vector<PendingOnLoad> on_load;
    // Java_* entry points of the libraries the bionic path loaded, for the JNI
    // bridge to register with the host runtime.
    std::vector<GuestExport> bionic_exports;
    // The libraries the guest's Java side loaded, handle by path, and the
    // address each name two libraries export binds to among them (see
    // LoadedByJava).
    std::map<std::string, std::uint32_t> java_loaded;
    std::unordered_map<std::string, std::uint32_t> bound;
    // Guards these, bionic_exports and loaded_libraries: System.load adds to
    // them from whichever thread the archive calls it on, while
    // System.loadLibrary and the bridge read them.
    mutable std::mutex exports_mutex;
    // Guest threads created by clone(). Each owns its machine; the machines stay
    // alive for as long as their thread runs, and the entry is dropped when the
    // thread exits so that the JIT code cache of a dead thread is released with
    // it.
    ARMBAT_LOCKABLE(std::mutex, spawned_mutex);
    std::vector<std::shared_ptr<A32Machine>> spawned;
    std::atomic<std::uint32_t> next_processor_id{1};
    // Exclusive-monitor slots of threads that have exited. Every guest thread
    // needs a slot of its own, and a game that re-creates worker threads would
    // run out of them in a long session; they are handed back here instead.
    std::mutex processor_mutex;
    std::vector<std::uint32_t> free_processors;
    // Wakes the spare builder when a thread takes a machine out of the pool, so
    // it refills right away instead of on a timer.
    std::condition_variable processor_cv;
    // Machines whose guest thread exited, keyed by the processor slot they ran
    // on. Guest threads are short: a Unity download worker lives for a hundred
    // milliseconds and spends almost all of it translating the same library
    // code its predecessor translated an instant earlier, so the cache is worth
    // more than the memory it holds. Kept bounded -- a game that creates a
    // thread per request for ever must not pin a cache per dead thread.
    std::unordered_map<std::uint32_t, std::shared_ptr<A32Machine>> warm_machines;
    static constexpr std::size_t kWarmMachineLimit = 32;
    // How many machines the background builder keeps ready. A build costs tens
    // of milliseconds, and the guest asks for threads in bursts: the pool is
    // refilled while nothing waits for it, so a burst finds machines instead of
    // paying for one per thread.
    //
    // Measured: the guest's first burst creates thirteen threads inside 120 ms,
    // and with a floor of three every thread past the third paid 8-13 ms for a
    // machine on the thread that asked for it. The builder has more than a
    // second of idle time before that burst, so a higher floor costs nothing but
    // address space and removes those builds from the guest's clock.
    static constexpr std::size_t kSpareTarget = 16;
    std::thread spare_builder;
    std::atomic<bool> spare_stop{false};
    // A processor id is the index at which the exclusive monitor keeps that
    // thread's reservation. Two live threads on one id would see each other's
    // reservations, which is the one way this container could make a lock-free
    // structure in the guest lose a store, so ownership is tracked from
    // hand-out to hand-back and a slot handed out twice is named in the log.
    std::array<std::int32_t, A32Machine::Config::kProcessorLimit> processor_owner{};

    void NoteProcessorTaken(std::uint32_t processor) {  // processor_mutex held
        if (processor >= processor_owner.size()) {
            return;
        }
        if (processor_owner[processor] != 0) {
            ARMBAT_LOG_ERROR("Armbat",
                             "monitor: slot %u handed to tid=%d while tid=%d holds it",
                             processor, ::gettid(), processor_owner[processor]);
        }
        processor_owner[processor] = ::gettid();
    }

    void NoteProcessorReturned(std::uint32_t processor) {  // processor_mutex held
        if (processor < processor_owner.size()) {
            processor_owner[processor] = 0;
        }
    }

    // Guest contexts lent to platform threads: the stacks and TLS blocks of
    // guest threads that do nothing but park, plus the machines the container
    // builds on top of them. A platform thread takes one on its first native
    // call and keeps it while it lives, because the guest keeps state in it --
    // errno, the allocator's thread cache -- and a thread that swapped contexts
    // would lose it between two calls.
    std::uint32_t contexts_addr = 0;
    // Slots in the pool. Changed under context_mutex; atomic because the log
    // lines read it outside the lock.
    std::atomic<int> context_count{0};
    // What growth needs to create a lender the way boot did. Set at boot before
    // the first slot is published, read only after.
    std::uint32_t lender_entry = 0;
    std::uint32_t lender_create = 0;
    std::uint32_t lender_attr = 0;
    ARMBAT_LOCKABLE(std::mutex, context_mutex);
    // Guarded by context_mutex. Slots below slots_created have had a lender and
    // are never reused; slot_adopted marks those whose lender joined the pool.
    int slots_created = 0;
    std::array<bool, kWorkerSlotLimit> slot_adopted{};
    // One thread grows the pool at a time; context_cv wakes threads waiting on
    // it. The _any variant because ARMBAT_LOCKABLE wraps the mutex under Tracy.
    bool growing = false;
    std::condition_variable_any context_cv;
    // Slots that are free to lend. A platform thread takes one on its first
    // native call and hands it back when it exits: ART keeps a pool of Java
    // threads and drops them as the pool shrinks, and a context that a dead
    // thread still holds is one the next native call cannot have.
    std::vector<int> free_contexts;
    std::vector<std::shared_ptr<A32Machine>> attached;

    std::uint32_t native_activity = 0;
    // The guest's reference to the activity object, once the stand-in activity
    // has named itself: ANativeActivity.clazz.
    std::uint32_t activity_object = 0;
    std::uint32_t native_window = 0;
    std::uint32_t native_callbacks = 0;
    // The AInputQueue the archive was handed; the container's own object, only
    // ever passed back to it.
    std::uint32_t native_input_queue = 0;
    // Whether the queue already rode along with a window (see SetNativeWindow).
    bool native_input_queue_with_window = false;
    // Handles the guest's own linker returned for the archive's libraries. The
    // HLE loader is empty on this path, so anything that has to look a symbol up
    // afterwards - ANativeActivity_onCreate above all - asks the guest.
    std::vector<std::uint32_t> bionic_handles;
    // The libraries the APK shipped, known before any of them is mapped. Their
    // initializers read the platform state the Java activity sets up, so a
    // library is opened on the guest's demand (System.loadLibrary or the
    // native-activity entry), never while the APK is being prepared.
    struct ArchiveLibrary {
        enum class State {
            Unloaded,
            Loading,
            Loaded,
            Failed,
        };
        std::string path;
        std::string file;
        std::string soname;
        std::vector<std::size_t> dependencies;
        State state = State::Unloaded;
        std::int32_t loading_thread = 0;
        std::uint32_t handle = 0;
        std::uint32_t on_load = 0;
        std::string error;
    };
    std::vector<ArchiveLibrary> archive;
    std::unordered_map<std::string, std::size_t> archive_by_name;
    // Guards archive state. Never held while the guest linker or a guest
    // constructor runs: those execute guest code and may load another library.
    std::mutex archive_mutex;
    std::condition_variable archive_cv;
    // The same libraries, with what a new launch needs to run their Java side
    // again: the file the archive loads, the name the image calls itself and
    // the address of its JNI_OnLoad. Includes an image the archive unpacked
    // and loaded itself (see LoadGuestLibrary).
    struct LoadedLibrary {
        std::uint32_t handle = 0;
        std::string path;
        std::string file;
        std::string soname;
        std::uint32_t on_load = 0;
    };
    std::vector<LoadedLibrary> loaded_libraries;
    // Where /data/data/<package> lands on the host. Created once, before the
    // guest can write anything. Set from the shell when the guest's tree lives
    // on the shared storage, otherwise derived from the cache directory.
    std::string data_root;
    // Where /sdcard/Android/data/<package> lands. Kept separate from data_root
    // because the platform keeps external files apart from private files.
    std::string external_root;
    // Where /sdcard/Android/obb/<package> lands, and the package the archive
    // was built as: the two halves of the path mapping for expansion files.
    std::string obb_root;
    std::string package_name;
    // The folder the guest sees as the root of its shared storage, i.e. what
    // /sdcard names: the container's tree under the device's shared storage.
    std::string shared_root;
    bool ready = false;
};

GuestContainer::GuestContainer() : impl_(std::make_unique<Impl>()) {
    impl_->owner = this;
    // The audio engine calls back into the guest from a thread of its own, so
    // the container hands OpenSL ES a way to reach a guest context there.
    SetGuestCallRunner([this](std::uint32_t entry, const std::vector<std::uint32_t>& args,
                              std::uint32_t* result_out) {
        std::uint32_t result = 0;
        std::uint32_t high = 0;
        const bool ok = RunOnGuestThread(entry, args, &result, &high);
        if (result_out != nullptr) {
            *result_out = result;
        }
        return ok;
    });
}

GuestContainer::~GuestContainer() {
    // The guest call thread runs on the arena, so it has to be gone before the
    // arena is.
    StopGuestCallThread();
    SetGuestCallRunner(nullptr);
    if (impl_->hle) {
        impl_->hle->CloseDispatch();
        ShutdownOpensles(*impl_->hle);
    }
    // The sensor handles point into that same arena; stop the pump that feeds
    // them first.
    StopGuestSensors();
	SetGuestKernel(nullptr);
}

void SetGuestNetworkEnabled(bool enabled) {
    g_guest_network_enabled.store(enabled, std::memory_order_relaxed);
}

bool GuestContainer::Start(std::string* error) {
    return impl_->Start(error);
}

bool GuestContainer::Started() const {
    return impl_->ready;
}

void GuestContainer::SetGuestStorage(const std::string& data_root,
                                     const std::string& external_root, const std::string& obb_root,
                                     const std::string& package_name,
                                     const std::string& shared_root) {
    impl_->data_root = data_root;
    impl_->external_root = external_root;
    impl_->obb_root = obb_root;
    impl_->package_name = package_name;
    impl_->shared_root = shared_root;
}

A32Machine& GuestContainer::Machine() { return *impl_->machine; }
GuestArena& GuestContainer::Arena() { return impl_->arena; }
GuestHeap& GuestContainer::Heap() { return *impl_->heap; }
HleRegistry& GuestContainer::Imports() { return *impl_->hle; }
DynamicLoader& GuestContainer::Modules() { return *impl_->dynamic; }
Elf32Loader& GuestContainer::Loader() { return *impl_->loader; }
JniBridge& GuestContainer::Jni() { return *impl_->jni; }

A32Machine* GuestContainer::Impl::BorrowedMachine(int* slot_out) {
    // One guest context per platform thread, taken on its first native call and
    // kept while the thread lives: the guest keeps errno and the allocator's
    // thread cache in the TLS block, so a thread that swapped contexts would
    // lose them between calls. It is handed back on the thread's way out.
    struct ThreadContext {
        Impl* owner = nullptr;
        A32Machine* machine = nullptr;
        int slot = -1;
        ~ThreadContext() {
            if (machine != nullptr && owner != nullptr &&
                g_context_owner.load(std::memory_order_acquire) ==
                    static_cast<void*>(owner)) {
                owner->ReleaseContext(slot, machine);
            }
            machine = nullptr;
        }
    };
    thread_local ThreadContext mine;
    if (mine.owner != this) {
        // The container was rebuilt under this thread (a second archive opened
        // in the same process): the old context belongs to the old one.
        mine.owner = this;
        mine.machine = nullptr;
        mine.slot = -1;
    }
    if (mine.machine == nullptr) {
        int slot = -1;
        mine.machine = AttachHere(&slot);
        if (mine.machine == nullptr) {
            return nullptr;
        }
        mine.slot = slot;
    }
    if (slot_out != nullptr) {
        *slot_out = mine.slot;
    }
    return mine.machine;
}

bool GuestContainer::RunOnGuestThread(std::uint32_t entry, const std::vector<std::uint32_t>& args,
                                      std::uint32_t* result, std::uint32_t* result_high) {
    int slot = -1;
    A32Machine* const machine = impl_->BorrowedMachine(&slot);
    if (machine == nullptr) {
        return false;
    }
    A32Machine& target = *machine;
    // A stop-the-world collector addresses the lender's identity. While this
    // platform thread is outside guest code the signal must go to the parked
    // lender so its guest thread runs the handler and acks; entering the guest
    // waits here until a signal the lender already received has finished.
    if (slot >= 0 && slot < static_cast<int>(kWorkerSlotLimit)) {
        {
            std::unique_lock lock(g_context_routing_mutex);
            const std::uint32_t lender_tid = g_lender_tid[slot].load(std::memory_order_acquire);
            A32Machine* const lender =
                lender_tid != 0 ? FindLiveGuestThread(lender_tid) : nullptr;
            if (g_borrower_guest_depth[slot].load(std::memory_order_relaxed) == 0 &&
                lender != nullptr) {
                g_context_routing_cv.wait(lock, [lender] {
                    return !lender->HasPendingSignal() && !lender->SignalDeliveryActive();
                });
            }
            g_borrower_guest_depth[slot].fetch_add(1, std::memory_order_acq_rel);
        }
        if (target.Executing()) {
            target.CallNested(entry, args);
        } else {
            target.CallFunction(entry, args);
        }
        for (;;) {
            bool drain = false;
            {
                std::lock_guard lock(g_context_routing_mutex);
                const std::uint32_t depth =
                    g_borrower_guest_depth[slot].load(std::memory_order_acquire);
                if (depth > 1) {
                    g_borrower_guest_depth[slot].fetch_sub(1, std::memory_order_acq_rel);
                    break;
                }
                if (target.HasPendingSignal()) {
                    drain = true;
                } else {
                    g_borrower_guest_depth[slot].store(0, std::memory_order_release);
                    g_context_routing_cv.notify_all();
                    break;
                }
            }
            if (drain) {
                target.RunSafePoint();
            }
        }
    } else if (target.Executing()) {
        target.CallNested(entry, args);
    } else {
        target.CallFunction(entry, args);
    }
    *result = target.Reg(0);
    *result_high = target.Reg(1);
    return true;
}
std::vector<GuestContainer::GuestExport> GuestContainer::BionicExports() const {
    const std::lock_guard lock(impl_->exports_mutex);
    return impl_->bionic_exports;
}

std::vector<GuestContainer::GuestExport> GuestContainer::LoadedByJava(
    const std::string& library) {
    std::map<std::string, std::uint32_t> loaded;
    std::vector<std::string> shared;
    {
        const std::lock_guard lock(impl_->exports_mutex);
        // The archive's own libraries come first, so a name finds the one
        // System.loadLibrary would.
        for (const Impl::LoadedLibrary& candidate : impl_->loaded_libraries) {
            if (NamesLibrary(library, candidate.path, candidate.file, candidate.soname)) {
                impl_->java_loaded[candidate.path] = candidate.handle;
                break;
            }
        }
        loaded = impl_->java_loaded;
        // Two images export a name when it is listed at two addresses; the same
        // image loaded under a second path lists it at the same one.
        std::unordered_map<std::string, std::uint32_t> first;
        std::unordered_set<std::string> twice;
        for (const GuestExport& entry : impl_->bionic_exports) {
            const auto [known, added] = first.emplace(entry.symbol, entry.address);
            if (!added && known->second != entry.address && twice.insert(entry.symbol).second) {
                shared.push_back(entry.symbol);
            }
        }
    }
    // Outside the lock: the guest's linker answers dlsym by running guest code,
    // on the loading thread as in LoadGuestLibrary. Without a context for this
    // thread nothing resolves, and every binding stays as it is.
    std::vector<std::pair<std::string, std::uint32_t>> resolved;
    A32Machine* const here = shared.empty() ? nullptr : impl_->MachineHere();
    if (here != nullptr) {
        for (const std::string& name : shared) {
            resolved.emplace_back(
                name, ResolveLoadedNative(loaded, name,
                                          [this, here](std::uint32_t handle, const std::string& symbol) {
                                              return impl_->bionic->Dlsym(*here, handle, symbol);
                                          }));
        }
    }
    std::vector<GuestExport> changed;
    const std::lock_guard lock(impl_->exports_mutex);
    for (const auto& [name, address] : resolved) {
        if (address == 0) {
            continue;
        }
        const auto [binding, added] = impl_->bound.emplace(name, address);
        if (!added && binding->second == address) {
            continue;
        }
        binding->second = address;
        changed.push_back(GuestExport{name, address});
    }
    return changed;
}

bool GuestContainer::Shadowed(const GuestExport& entry) const {
    const std::lock_guard lock(impl_->exports_mutex);
    const auto found = impl_->bound.find(entry.symbol);
    return found != impl_->bound.end() && found->second != entry.address;
}

std::string GuestContainer::NotifyNative(int index, std::uint32_t argument, bool has_argument) {
    if (impl_->native_callbacks == 0) {
        return std::string();
    }
    std::uint32_t callback = 0;
    std::memcpy(&callback, impl_->arena.Ptr(impl_->native_callbacks + index * 4),
                sizeof(callback));
    if (callback == 0) {
        return std::string();
    }
    ARMBAT_LOG_INFO("Armbat", "native activity: callback %d enter 0x%08x",
                        index, callback);
    // The platform may deliver a callback while guest code is still on this
    // thread (a Java method the guest called reaches the host activity
    // lifecycle again), and a running Jit cannot be re-entered. The callback
    // belongs to the machine of the calling thread.
    A32Machine& target =
        CurrentGuestMachine() != nullptr ? *CurrentGuestMachine() : *impl_->machine;
    const bool nested = target.Executing();
    ARMBAT_LOG_INFO("Armbat",
                        "native activity: callback %d %s tid=%d current=%p machine=%p busy=%d owner=%d",
                        index, nested ? "nested" : "top level", ::gettid(),
                        static_cast<const void*>(CurrentGuestMachine()), static_cast<void*>(&target),
                        impl_->machine->Busy() ? 1 : 0,
                        static_cast<int>(impl_->machine->BusyThread()));
    if (has_argument) {
        if (nested) {
            target.CallNested(callback, {impl_->native_activity, argument});
        } else {
            target.CallFunction(callback, {impl_->native_activity, argument});
        }
    } else {
        if (nested) {
            target.CallNested(callback, {impl_->native_activity});
        } else {
            target.CallFunction(callback, {impl_->native_activity});
        }
    }
    char line[160];
    std::snprintf(line, sizeof(line), "native activity: callback %d at 0x%08x%s\n", index,
                  callback, target.LastError().c_str());
    return line;
}

std::string GuestContainer::SetNativeWindow(void* window) {
    if (window == nullptr) {
        if (impl_->native_window != 0) {
            const std::uint32_t previous = impl_->native_window;
            impl_->native_window = 0;
            return NotifyNative(10, previous, true);  // onNativeWindowDestroyed
        }
        return std::string();
    }

    impl_->native_window = RegisterHostHandle(window);
    std::string report = NotifyNative(7, impl_->native_window, true);   // created
    report += NotifyNative(8, impl_->native_window, true);              // resized
    report += NotifyNative(9, impl_->native_window, true);              // redraw needed
    // The input queue belongs to the window that was just accepted: the platform
    // hands the activity its input channel with the surface, again for every new
    // window, and the activity answers it with a command of its own. That
    // command is the last one in the queue for a launch, and it is what tells an
    // engine whose window handling only stores the window that the window is
    // ready -- an engine that creates its game from the *next* command stays
    // parked in the poll it entered after handling the window without it.
    //
    // Only the first window brings it, though. The stand-in's SurfaceView is
    // detached and attached again whenever another activity takes the host's
    // content, and the surface it creates on its return is a new window for
    // the same activity: a device hands such an activity a new surface but
    // keeps its input channel, and never repeats onInputQueueCreated for it.
    // Repeated, the glue detaches the queue it holds -- which ends that queue
    // -- and attaches a new one on whichever looper the callback runs on.
    if (!impl_->native_input_queue_with_window) {
        impl_->native_input_queue_with_window = true;
        report += SetNativeInputQueue();
    }
    return report;
}

std::string GuestContainer::ResizeNativeWindow() {
    if (impl_->native_window == 0) {
        return std::string();
    }
    // The platform calls the activity twice for a surface that changed size:
    // resized, then redraw needed, both with the same window. An engine that
    // reads its viewport from the callback instead of from eglQuerySurface
    // needs both; the window handle itself does not change.
    std::string report = NotifyNative(8, impl_->native_window, true);   // resized
    report += NotifyNative(9, impl_->native_window, true);              // redraw needed
    return report;
}

std::string GuestContainer::RedrawNativeWindow() {
    if (impl_->native_window == 0) {
        return std::string();
    }
    return NotifyNative(9, impl_->native_window, true);   // redraw needed
}

std::string GuestContainer::SetNativeInputQueue() {
    if (impl_->native_input_queue == 0) {
        return std::string();
    }
    return NotifyNative(11, impl_->native_input_queue, true);   // input queue created
}

void GuestContainer::SetActivityObject(std::uint32_t handle) { impl_->activity_object = handle; }

std::string GuestContainer::StartNativeActivity(const std::string& data_path) {
    std::string report;

    std::uint32_t entry = 0;
    // The archive's own libraries are mapped by the guest's linker on the
    // bionic path, where the HLE loader never saw them, so the entry point comes
    // from the guest's dlsym first.
    std::vector<std::uint32_t> handles;
    {
        const std::lock_guard lock(impl_->exports_mutex);
        handles = impl_->bionic_handles;
    }
    for (const std::uint32_t handle : handles) {
        entry = impl_->bionic != nullptr ? impl_->bionic->Dlsym(handle, "ANativeActivity_onCreate") : 0;
        if (entry != 0) {
            break;
        }
    }
    // The native-activity library is normally mapped lazily: on a device the
    // platform loads the manifest's android.app.lib_name before it calls the
    // activity's onCreate. Find which archive image exports the entry and map
    // that image (and its dependencies) only now, after the paths are known.
    if (entry == 0 && impl_->bionic != nullptr) {
        std::vector<std::size_t> candidates;
        {
            const std::lock_guard lock(impl_->archive_mutex);
            for (std::size_t index = 0; index < impl_->archive.size(); ++index) {
                if (impl_->archive[index].state == Impl::ArchiveLibrary::State::Unloaded) {
                    candidates.push_back(index);
                }
            }
        }
        for (const std::size_t index : candidates) {
            const std::string candidate_path = impl_->archive[index].path;
            const std::vector<unsigned char> image = ReadWholeFile(candidate_path);
            const std::vector<std::string> functions =
                ReadDynamicFunctionNames(image.data(), image.size());
            bool has_entry = false;
            for (const std::string& name : functions) {
                if (name == "ANativeActivity_onCreate") {
                    has_entry = true;
                    break;
                }
            }
            if (!has_entry) {
                continue;
            }
            std::string load_error;
            if (!LoadArchiveLibraryAt(index, &load_error)) {
                report += "native activity: " + candidate_path + ": " + load_error + "\n";
                continue;
            }
            std::uint32_t handle = 0;
            {
                const std::lock_guard lock(impl_->archive_mutex);
                handle = impl_->archive[index].handle;
            }
            if (handle != 0) {
                entry = impl_->bionic->Dlsym(handle, "ANativeActivity_onCreate");
            }
            if (entry != 0) {
                break;
            }
        }
    }
    for (const LoadedLibrary& library : impl_->dynamic->Libraries()) {
        if (entry != 0) {
            break;
        }
        const std::uint32_t symbol = impl_->dynamic->Symbol(library.base, "ANativeActivity_onCreate");
        if (symbol != 0) {
            entry = symbol;
        }
    }
    if (entry == 0) {
        return report + "native activity: the archive exports no ANativeActivity_onCreate\n";
    }

    const auto allocate = [this](std::uint32_t size) { return impl_->heap->Allocate(size); };
    const auto write_word = [this](std::uint32_t at, std::uint32_t value) {
        std::memcpy(impl_->arena.Ptr(at), &value, sizeof(value));
    };
    const auto write_string = [&](const std::string& text) -> std::uint32_t {
        const std::uint32_t address = allocate(static_cast<std::uint32_t>(text.size() + 1));
        if (address != 0) {
            std::memcpy(impl_->arena.Ptr(address), text.c_str(), text.size() + 1);
        }
        return address;
    };

    // struct ANativeActivity, ten 32-bit fields, and its sixteen callbacks. The
    // callbacks are filled in by the archive itself during on_create; the
    // container only has to hand it writable memory.
    constexpr std::uint32_t kActivitySize = 40;
    constexpr std::uint32_t kCallbackCount = 16;
    const std::uint32_t activity = allocate(kActivitySize);
    const std::uint32_t callbacks = allocate(kCallbackCount * 4);
    if (activity == 0 || callbacks == 0) {
        return "native activity: out of guest memory\n";
    }
    std::memset(impl_->arena.Ptr(activity), 0, kActivitySize);
    std::memset(impl_->arena.Ptr(callbacks), 0, kCallbackCount * 4);

    // The platform hands a native activity its internal data directory, and that
    // is the only place its files can live. The shell points it at the guest's
    // tree on the shared storage, which is also what the guest's own context
    // answers for getFilesDir and getObbDir: a library that compares these paths
    // with the framework's must see the same strings.
    const std::string root =
        !data_path.empty() ? data_path
        : !impl_->data_root.empty()
            ? impl_->data_root
            : std::string("/data/data/") +
                  (impl_->package_name.empty() ? "dev.armbat" : impl_->package_name);
    const std::string external_root =
        !impl_->external_root.empty() ? impl_->external_root : root;
    const std::uint32_t internal_path = write_string(root + "/files");
    const std::uint32_t external_path = write_string(external_root + "/files");
    // The platform never leaves obbPath null: it points at the app's expansion
    // directory, empty or not. A guest that wraps every one of these fields in a
    // std::string throws on a null.
    const std::string obb = !impl_->obb_root.empty() ? impl_->obb_root : root + "/obb";
    const std::uint32_t obb_path = write_string(obb);

    // android.app.NativeActivity hands native code the AssetManager of its own
    // context, and the archive's activity answers getAssets with the archive's.
    std::uint32_t assets = 0;
    JNIEnv* const env = impl_->jni->HostEnvironment();
    jobject const context = impl_->jni->ResolveGuestObject(impl_->activity_object);
    if (env != nullptr && context != nullptr) {
        jclass const type = env->GetObjectClass(context);
        const jmethodID get_assets =
            env->GetMethodID(type, "getAssets", "()Landroid/content/res/AssetManager;");
        jobject const java_assets =
            get_assets != nullptr ? env->CallObjectMethod(context, get_assets) : nullptr;
        if (env->ExceptionCheck()) {
            env->ExceptionDescribe();
            env->ExceptionClear();
        }
        if (java_assets != nullptr) {
            assets = AdoptAssetManager(impl_->jni->KeepObject(env, java_assets));
            env->DeleteLocalRef(java_assets);
        }
        env->DeleteLocalRef(type);
    }
    // The platform never starts a native activity without one. The guest still
    // starts, but every asset it opens through the activity will fail.
    if (assets == 0) {
        ARMBAT_LOG_ERROR("Armbat", "native activity: no asset manager from getAssets");
    }

    write_word(activity + 0, callbacks);
    write_word(activity + 4, impl_->jni->GuestVm());
    write_word(activity + 8, impl_->jni->GuestEnv());
    write_word(activity + 12, impl_->activity_object);  // clazz
    write_word(activity + 16, internal_path);
    write_word(activity + 20, external_path);
    write_word(activity + 24, 24);  // sdkVersion
    write_word(activity + 28, 0);   // instance
    write_word(activity + 32, assets);
    write_word(activity + 36, obb_path);

    ARMBAT_LOG_INFO("Armbat",
                        "native activity struct: callbacks=0x%08x vm=0x%08x env=0x%08x clazz=0x%08x "
                        "sdk=%d instance=0x%08x assets=0x%08x",
                        callbacks, impl_->jni->GuestVm(), impl_->jni->GuestEnv(),
                        impl_->activity_object, 24, 0, assets);

    impl_->native_activity = activity;
    impl_->native_callbacks = callbacks;

    const std::uint32_t result = impl_->Invoke(entry, {activity, 0, 0});

    {
        std::uint32_t vm = 0;
        std::uint32_t env = 0;
        std::uint32_t instance = 0;
        std::memcpy(&vm, impl_->arena.Ptr(activity + 4), sizeof(vm));
        std::memcpy(&env, impl_->arena.Ptr(activity + 8), sizeof(env));
        std::memcpy(&instance, impl_->arena.Ptr(activity + 28), sizeof(instance));
        ARMBAT_LOG_INFO("Armbat",
                            "native activity after on_create: vm=0x%08x env=0x%08x instance=0x%08x",
                            vm, env, instance);

    }

    std::string table = "native activity: callbacks";
    for (int index = 0; index < 16; ++index) {
        std::uint32_t value = 0;
        std::memcpy(&value, impl_->arena.Ptr(callbacks + index * 4), sizeof(value));
        char cell[16];
        std::snprintf(cell, sizeof(cell), " %08x", value);
        table += cell;
    }
    ARMBAT_LOG_INFO("Armbat", "%s", table.c_str());

    // The platform hands a native activity its input queue: the glue keeps the
    // pointer and drives it from its own loop. It is delivered with the window,
    // not at onCreate: the glue answers the callback by waiting for its own
    // thread to accept the queue, and before the window arrives that thread is
    // still starting the engine -- the wait would never return. The pointer is
    // prepared here and handed over in SetNativeWindow.
    impl_->native_input_queue = impl_->hle->AllocateData(8);
    impl_->native_input_queue_with_window = false;

    char line[192];
    std::snprintf(line, sizeof(line), "native activity: on_create 0x%08x returned 0x%08x (%s)\n",
                  entry, result, impl_->machine->LastError().c_str());
    report += line;
    return report;
}

std::string GuestContainer::MapPath(const std::string& guest_path) const {
    if (!impl_->kernel) {
        return guest_path;
    }
    return impl_->kernel->MapPath(guest_path);
}

std::string GuestContainer::DescribeAddress(std::uint32_t address) const {
    for (const LoadedLibrary& library : impl_->dynamic->Libraries()) {
        if (address < library.base || address >= library.base + library.image_size) {
            continue;
        }
        std::uint32_t nearest = 0;
        std::string name = "?";
        for (const auto& [symbol, value] : impl_->loader->Exports(library)) {
            if (value <= address && value >= nearest) {
                nearest = value;
                name = symbol;
            }
        }
        char line[512];
        std::snprintf(line, sizeof(line), "%s+0x%x in %s", library.soname.c_str(),
                      address - library.base, name.c_str());
        return line;
    }
    return "outside the loaded images";
}

bool GuestContainer::CallOnLoad(const std::string& library, std::uint32_t* version) {
    // The entry is taken out of the list before it runs. It is guest code, and
    // an archive loads libraries from it: a protector's JNI_OnLoad calls
    // System.loadLibrary for the next stage, and a stub the archive unpacked
    // goes through System.load. Either appends to this very list, which
    // reallocates it; an iterator taken before the guest ran would then move
    // elements out of freed memory. Removing it first also means a nested load
    // of the same library cannot run the entry twice.
    PendingOnLoad pending;
    bool found = false;
    for (auto entry = impl_->on_load.begin(); entry != impl_->on_load.end(); ++entry) {
        if (!NamesLibrary(library, entry->path, entry->file, entry->soname)) {
            continue;
        }
        pending = *entry;
        impl_->on_load.erase(entry);
        found = true;
        break;
    }
    if (!found) {
        return false;
    }
    // The entry runs on the thread that is loading the library, the way an
    // imported native does: JNI_OnLoad is guest code reached from Java, and a
    // platform thread has no ARM stack or TLS of its own. The boot machine
    // cannot stand in for it -- that thread may still be parked in the boot
    // program, and its registers and TLS belong to it alone.
    const std::uint32_t vm = impl_->jni->GuestVm();
    std::uint32_t value = 0;
    if (A32Machine* current = CurrentGuestMachine(); current != nullptr) {
        // A load issued by guest code that this call already runs: it nests
        // on that thread's machine, where the Java frame above it lives.
        if (current->Executing()) {
            current->CallNested(pending.entry, {vm, 0});
        } else {
            current->CallFunction(pending.entry, {vm, 0});
        }
        value = current->Reg(0);
    } else {
        std::uint32_t high = 0;
        if (!RunOnGuestThread(pending.entry, {vm, 0}, &value, &high)) {
            impl_->on_load.push_back(pending);
            return false;
        }
    }
    // A refusing entry leaves the library unloaded on the platform, and the
    // next load tries it again: a caller that has set up the state the entry
    // reads by then gets a different answer. A successful one never runs a
    // second time.
    if (value == 0) {
        impl_->on_load.push_back(pending);
    }
    if (version != nullptr) {
        *version = value;
    }
    return true;
}

bool GuestContainer::LoadArchiveLibraryAt(std::size_t index, std::string* error) {
    const auto fail = [&](const std::string& reason) {
        if (error != nullptr) {
            *error = reason;
        }
        return false;
    };

    {
        std::unique_lock lock(impl_->archive_mutex);
        if (index >= impl_->archive.size()) {
            return fail("archive library index is out of range");
        }
        Impl::ArchiveLibrary& library = impl_->archive[index];
        if (library.state == Impl::ArchiveLibrary::State::Loaded) {
            return true;
        }
        if (library.state == Impl::ArchiveLibrary::State::Failed) {
            return fail(library.error);
        }
        if (library.state == Impl::ArchiveLibrary::State::Loading) {
            if (library.loading_thread == ::gettid()) {
                // A dependency cycle through guest constructors: the image is
                // already being mapped on this thread, so there is nothing left
                // for the inner request to do.
                return true;
            }
            impl_->archive_cv.wait(lock, [this, index] {
                const Impl::ArchiveLibrary::State state = impl_->archive[index].state;
                return state != Impl::ArchiveLibrary::State::Loading;
            });
            Impl::ArchiveLibrary& settled = impl_->archive[index];
            if (settled.state == Impl::ArchiveLibrary::State::Loaded) {
                return true;
            }
            if (settled.state == Impl::ArchiveLibrary::State::Failed) {
                return fail(settled.error);
            }
            // Failed before this thread could help; a fresh caller may retry.
            // Fall through only by recursing outside the lock.
            return LoadArchiveLibraryAt(index, error);
        }
        library.state = Impl::ArchiveLibrary::State::Loading;
        library.loading_thread = ::gettid();
    }

    const std::string path = impl_->archive[index].path;
    const std::vector<std::size_t> dependencies = impl_->archive[index].dependencies;
    const auto remember_failure = [&](const std::string& reason) {
        {
            const std::lock_guard lock(impl_->archive_mutex);
            Impl::ArchiveLibrary& library = impl_->archive[index];
            library.state = Impl::ArchiveLibrary::State::Failed;
            library.error = reason;
            library.loading_thread = 0;
        }
        impl_->archive_cv.notify_all();
        if (error != nullptr) {
            *error = reason;
        }
        return false;
    };

    for (const std::size_t dependency : dependencies) {
        std::string dependency_error;
        if (!LoadArchiveLibraryAt(dependency, &dependency_error)) {
            const std::string name = impl_->archive[dependency].file;
            return remember_failure(name + ": " + dependency_error);
        }
    }

    std::vector<unsigned char> image = ReadWholeFile(path);
    std::string load_path;
    std::string prepare_error;
    if (!PrepareGuestLibraryForLinker(impl_->armbat_root, path, &image, &load_path,
                                      &prepare_error)) {
        return remember_failure(prepare_error);
    }
    // The linker runs on the loading thread, as dlopen does on a device. Its
    // own lock orders this thread against every other, and the Java callback
    // that asked for the library already has a guest context on this machine.
    A32Machine* const here = impl_->MachineHere();
    if (here == nullptr) {
        return remember_failure("no guest context for this thread");
    }
    const std::uint32_t handle = impl_->bionic->Dlopen(*here, load_path, 2 /*RTLD_NOW*/);
    if (handle == 0) {
        std::string reason = impl_->bionic->LastError(*here);
        if (reason.empty()) {
            reason = "the guest's linker refused " + path;
        }
        return remember_failure(reason);
    }
    const std::uint32_t on_load = impl_->bionic->Dlsym(*here, handle, "JNI_OnLoad");
    const std::string file = impl_->archive[index].file;
    const std::string soname = impl_->archive[index].soname;
    // Entry points the archive's Java side can call after this library is
    // loaded. Their names come from the image, their addresses from the guest's
    // linker on the machine that just mapped it.
    std::vector<GuestExport> java_exports;
    for (const std::string& name : ReadDynamicFunctionNames(image.data(), image.size())) {
        if (name.rfind("Java_", 0) != 0) {
            continue;
        }
        const std::uint32_t address = impl_->bionic->Dlsym(*here, handle, name);
        if (address != 0) {
            java_exports.push_back(GuestExport{name, address});
        }
    }
    {
        const std::lock_guard lock(impl_->exports_mutex);
        impl_->bionic_handles.push_back(handle);
        impl_->loaded_libraries.push_back(
            Impl::LoadedLibrary{handle, path, file, soname, on_load});
        impl_->bionic_exports.insert(impl_->bionic_exports.end(), java_exports.begin(),
                                     java_exports.end());
        if (on_load != 0) {
            impl_->on_load.push_back(PendingOnLoad{path, file, soname, on_load});
        }
    }
    {
        const std::lock_guard lock(impl_->archive_mutex);
        Impl::ArchiveLibrary& library = impl_->archive[index];
        library.handle = handle;
        library.on_load = on_load;
        library.state = Impl::ArchiveLibrary::State::Loaded;
        library.loading_thread = 0;
    }
    impl_->archive_cv.notify_all();
    const std::string label =
        soname == file ? file : file + " (" + soname + ")";
    ARMBAT_LOG_INFO("Armbat", "startup: %s loaded on demand (natives=%zu)", label.c_str(),
                    java_exports.size());
    return true;
}

bool GuestContainer::LoadArchiveLibrary(const std::string& name, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    std::size_t index = 0;
    {
        const std::lock_guard lock(impl_->archive_mutex);
        auto found = impl_->archive_by_name.find(name);
        if (found == impl_->archive_by_name.end()) {
            const std::string file = LibraryFile(name);
            if (file != name) {
                found = impl_->archive_by_name.find(file);
            }
        }
        if (found == impl_->archive_by_name.end()) {
            return false;
        }
        index = found->second;
    }
    return LoadArchiveLibraryAt(index, error);
}

GuestContainer::LoadResult GuestContainer::LoadGuestLibrary(const std::string& path,
                                                            std::string* error) {
    // The archive hands over a host path: its Java half runs in this process
    // and built the name from the context's own directory. Only an ELF32 ARM
    // image belongs to the guest; a 64-bit image, or a file the unpacker wrote
    // half-way, is the platform's to refuse, and it names that reason better.
    std::vector<unsigned char> image = ReadWholeFile(path);
    const bool elf = image.size() >= 52 && image[0] == 0x7f && image[1] == 'E' &&
                     image[2] == 'L' && image[3] == 'F';
    if (!elf || image[4] != 1 /*ELFCLASS32*/ || image[5] != 1 /*ELFDATA2LSB*/) {
        return LoadResult::NotGuestImage;
    }
    const std::uint16_t machine =
        static_cast<std::uint16_t>(image[18] | (static_cast<std::uint16_t>(image[19]) << 8));
    if (machine != 40 /*EM_ARM*/) {
        return LoadResult::NotGuestImage;
    }
    // An image the archive shipped goes through the catalog, so a library the
    // guest loads by path shares its mapped state with System.loadLibrary.
    {
        std::size_t archive_index = impl_->archive.size();
        {
            const std::lock_guard lock(impl_->archive_mutex);
            for (std::size_t index = 0; index < impl_->archive.size(); ++index) {
                if (impl_->archive[index].path == path) {
                    archive_index = index;
                    break;
                }
            }
        }
        if (archive_index < impl_->archive.size()) {
            const bool loaded = LoadArchiveLibraryAt(archive_index, error);
            return loaded ? LoadResult::Loaded : LoadResult::Failed;
        }
    }
    // Loading the same file twice is a no-op on the platform; running the entry
    // again would bind its natives twice.
    {
        const std::lock_guard lock(impl_->exports_mutex);
        for (const Impl::LoadedLibrary& library : impl_->loaded_libraries) {
            if (library.path == path) {
                return LoadResult::Loaded;
            }
        }
    }
    // The API 24 linker reads DT_NEEDED through section headers; unpacked
    // protectors often ship ELF files whose section offsets are zeroed.
    std::string load_path;
    std::string prepare_error;
    if (!PrepareGuestLibraryForLinker(impl_->armbat_root, path, &image, &load_path,
                                      &prepare_error)) {
        *error = prepare_error;
        return LoadResult::Failed;
    }
    // The linker runs on the loading thread, as dlopen does on a device, and its
    // own lock orders this thread against every other. The main machine is the
    // main thread's, which may be inside a callback on it right now.
    A32Machine* const here = impl_->MachineHere();
    if (here == nullptr) {
        *error = "no guest context for this thread";
        return LoadResult::Failed;
    }
    const std::uint32_t handle = impl_->bionic->Dlopen(*here, load_path, 2 /*RTLD_NOW*/);
    if (handle == 0) {
        // Never empty: the caller reads "" as an image that is not the guest's.
        *error = impl_->bionic->LastError(*here);
        if (error->empty()) {
            *error = "the guest's linker refused " + path;
        }
        return LoadResult::Failed;
    }
    const std::size_t slash = path.find_last_of('/');
    const std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
    const std::uint32_t on_load = impl_->bionic->Dlsym(*here, handle, "JNI_OnLoad");
    {
        const std::lock_guard lock(impl_->exports_mutex);
        impl_->loaded_libraries.push_back(Impl::LoadedLibrary{handle, path, file, file, on_load});
    }
    if (on_load != 0) {
        impl_->on_load.push_back(PendingOnLoad{path, file, file, on_load});
    }
    // Exported entry points, collected the same way an archive library's are at
    // startup: the JNI bridge binds them to the classes of the loader in use.
    for (const std::string& name : ReadDynamicFunctionNames(image.data(), image.size())) {
        if (name.rfind("Java_", 0) != 0) {
            continue;
        }
        const std::uint32_t address = impl_->bionic->Dlsym(*here, handle, name);
        if (address != 0) {
            const std::lock_guard lock(impl_->exports_mutex);
            impl_->bionic_exports.push_back(GuestExport{name, address});
        }
    }
    return LoadResult::Loaded;
}

void GuestContainer::RearmOnLoad() {
    impl_->on_load.clear();
    const std::lock_guard lock(impl_->exports_mutex);
    for (const Impl::LoadedLibrary& library : impl_->loaded_libraries) {
        if (library.on_load != 0) {
            impl_->on_load.push_back(
                PendingOnLoad{library.path, library.file, library.soname, library.on_load});
        }
    }
}

std::string GuestContainer::LoadApk(const std::string& apk_path, const std::string& cache_dir,
                                    std::uint32_t target_sdk, std::string* error) {
    std::string report = "apk: " + apk_path + "\n";

    auto apk_holder = std::make_unique<GuestApk>();
    GuestApk& apk = *apk_holder;
    std::string apk_error;
    if (!apk.Open(apk_path, &apk_error)) {
        *error = apk_error;
        return report + "open failed: " + apk_error + "\n";
    }
    const std::vector<std::string> libraries = apk.NativeLibraries();
    report += "entries: " + std::to_string(apk.Entries().size()) + "\n";
    if (const GuestApk::Entry* dex = apk.Find("classes.dex")) {
        report += "classes.dex: " + std::to_string(dex->size / 1024) + " KB\n";
    }
    report += "arm32 libraries: " + std::to_string(libraries.size()) + "\n";
    if (libraries.empty()) {
        // Not a failure: plenty of applications are pure Java. The shell says so
        // instead of pretending the native side did anything.
        report += "no lib/armeabi-v7a or lib/armeabi entries\n";
        return report;
    }
    report += "abi: " + apk.AbiDirectory() + "\n";

    impl_->apk = std::move(apk_holder);

    if (!impl_->StartBionic(cache_dir, target_sdk, error)) {
        char line[192];
        std::snprintf(line, sizeof(line), "bionic: syscalls=%llu last=0x%x unimplemented=0x%x\n",
                      static_cast<unsigned long long>(impl_->kernel->Calls()),
                      static_cast<std::uint32_t>(impl_->kernel->LastNumber()),
                      impl_->kernel->LastUnimplemented());
        return report + line + "bionic: failed: " + *error + impl_->kernel->RecentPaths() + "\n";
    }
    report += impl_->bionic->Describe() + "\n";

    // Startup cost is the container's own problem: a phone kills an activity
    // whose main thread is busy for five seconds, and one number per step says
    // which step to attack.
    const auto launch_started = std::chrono::steady_clock::now();
    auto launch_stamp = [&launch_started](const char* what) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - launch_started);
        ARMBAT_LOG_INFO("Armbat", "startup: %s at %lld ms", what,
                            static_cast<long long>(elapsed.count()));
    };
    launch_stamp("booted");

    // The guest's own resolver asks netd, which a container does not have, so
    // the shim goes into the global symbol group before any application library
    // is mapped: the application's getaddrinfo() then finds it first, and a
    // server address a player typed resolves like it does on a phone. A missing
    // shim is not fatal -- it costs name lookups only.
    const std::uint32_t net_handle =
        impl_->bionic->Dlopen("/system/lib/libarmbat_net.so", 2 /*RTLD_NOW*/);
    if (net_handle == 0) {
        ARMBAT_LOG_WARN("Armbat", "resolve shim not loaded: %s",
                        impl_->bionic->LastError().c_str());
    } else if (impl_->bionic->Dlsym(net_handle, "getaddrinfo") == 0) {
        ARMBAT_LOG_WARN("Armbat", "network: resolver loaded but getaddrinfo is not exported");
    } else {
        ARMBAT_LOG_INFO("Armbat", "network: guest DNS resolver loaded and exported");
    }

    // bionic reads properties from /dev/__properties__, which this container
    // does not have: every name would answer an empty string, a state no device
    // produces. The shim answers from the guest's device profile and goes into
    // the global symbol group before the application for the same reason the
    // resolver does -- a library mapped later binds its property reads to it.
    const std::uint32_t props_handle =
        impl_->bionic->Dlopen("/system/lib/libarmbat_props.so", 2 /*RTLD_NOW*/);
    if (props_handle == 0) {
        ARMBAT_LOG_WARN("Armbat", "property shim not loaded: %s",
                        impl_->bionic->LastError().c_str());
    } else if (impl_->bionic->Dlsym(props_handle, "__system_property_get") == 0) {
        ARMBAT_LOG_WARN("Armbat",
                        "property shim loaded but __system_property_get is not exported");
    } else {
        ARMBAT_LOG_INFO("Armbat", "platform properties: guest profile loaded and exported");
    }

    // Old bionic stdio statically linked into an application expects its
    // 32-bit seek callback in the legacy FILE slot, which current libc leaves
    // empty. The shim fills it for streams the application creates; it goes
    // into the global symbol group before the application for the same reason
    // as the resolver and property shims.
    const std::uint32_t stdio_handle =
        impl_->bionic->Dlopen("/system/lib/libarmbat_stdio.so", 2 /*RTLD_NOW*/);
    if (stdio_handle == 0) {
        ARMBAT_LOG_WARN("Armbat", "stdio compatibility shim not loaded: %s",
                        impl_->bionic->LastError().c_str());
    } else if (impl_->bionic->Dlsym(stdio_handle, "fopen") == 0) {
        ARMBAT_LOG_WARN("Armbat", "stdio shim loaded but fopen is not exported");
    } else {
        ARMBAT_LOG_INFO("Armbat", "stdio: legacy stream layout compatibility loaded");
    }

    // API 26 symbols absent from the API 24 libc bind here before the app loads.
    const std::uint32_t compat_handle =
        impl_->bionic->Dlopen("/system/lib/libarmbat_compat.so", 2 /*RTLD_NOW*/);
    if (compat_handle == 0) {
        ARMBAT_LOG_WARN("Armbat", "compat shim not loaded: %s",
                        impl_->bionic->LastError().c_str());
    } else if (impl_->bionic->Dlsym(compat_handle, "nl_langinfo") == 0) {
        ARMBAT_LOG_WARN("Armbat", "compat shim loaded but nl_langinfo is not exported");
    } else {
        ARMBAT_LOG_INFO("Armbat", "compat: API 26 symbols loaded");
    }

    // Every archive's libraries go into this one directory. On a device it only
    // holds the application's own, so what the last archive left has to go: the
    // linker looks here first and would take its libcrypto.so for the platform's.
    {
        const std::vector<std::string> own = apk.NativeLibraries();
        std::vector<std::filesystem::path> stale;
        std::error_code code;
        for (std::filesystem::directory_iterator it(impl_->app_lib_dir, code), end;
             !code && it != end; it.increment(code)) {
            if (std::find(own.begin(), own.end(), it->path().filename().string()) == own.end()) {
                stale.push_back(it->path());
            }
        }
        for (const std::filesystem::path& path : stale) {
            std::filesystem::remove(path, code);
        }
        // Repaired images are derived from this archive and safe to rebuild.
        std::filesystem::remove_all(impl_->armbat_root + "/guest-libs", code);
    }
    std::vector<GuestApk::ExtractedNative> extracted;
    std::string extract_error;
    if (!apk.ExtractNativeLibraries(impl_->app_lib_dir, &extracted, &extract_error)) {
        *error = extract_error;
        return report + "bionic: extract failed: " + extract_error + "\n";
    }
    launch_stamp("libraries extracted");
    report += "bionic: app libraries " + std::to_string(extracted.size()) + "\n";
    impl_->on_load.clear();
    impl_->bionic_handles.clear();
    {
        const std::lock_guard lock(impl_->exports_mutex);
        impl_->bionic_exports.clear();
        impl_->java_loaded.clear();
        impl_->bound.clear();
        impl_->loaded_libraries.clear();
    }

    // Maps every name an archive library answers to: the name of its file and
    // the soname other images put in DT_NEEDED.
    std::unordered_map<std::string, std::size_t> by_name;
    for (std::size_t index = 0; index < extracted.size(); ++index) {
        by_name.emplace(extracted[index].file, index);
        by_name.emplace(extracted[index].soname, index);
    }
    // Builds the catalog only. A library is mapped by the guest's linker when
    // its Java side first asks for it, so its ELF initializers run after the
    // activity has published the paths and state they read.
    std::vector<Impl::ArchiveLibrary> archive;
    archive.reserve(extracted.size());
    for (std::size_t index = 0; index < extracted.size(); ++index) {
        const GuestApk::ExtractedNative& library = extracted[index];
        Impl::ArchiveLibrary entry;
        entry.path = impl_->app_lib_dir + "/" + library.file;
        entry.file = library.file;
        entry.soname = library.soname;
        for (const std::string& needed : library.needed) {
            const auto found = by_name.find(needed);
            if (found != by_name.end() && found->second != index) {
                entry.dependencies.push_back(found->second);
            }
        }
        char line[320];
        const std::string label = library.soname == library.file
                                      ? library.file
                                      : library.file + " (" + library.soname + ")";
        std::snprintf(line, sizeof(line), "  %-28s dependencies=%zu (load on demand)\n",
                      label.c_str(), entry.dependencies.size());
        report += line;
        archive.push_back(std::move(entry));
    }
    {
        const std::lock_guard lock(impl_->archive_mutex);
        impl_->archive = std::move(archive);
        impl_->archive_by_name.clear();
        for (std::size_t index = 0; index < impl_->archive.size(); ++index) {
            impl_->archive_by_name.emplace(impl_->archive[index].file, index);
            impl_->archive_by_name.emplace(impl_->archive[index].soname, index);
        }
    }
    launch_stamp("libraries indexed");
    return report;
}

namespace {

// With g_context_routing_mutex held.
std::uint32_t RoutedThread(std::uint32_t tid) {
    for (std::uint32_t i = 0; i < kWorkerSlotLimit; ++i) {
        if (g_lender_tid[i].load(std::memory_order_acquire) != tid) {
            continue;
        }
        const std::uint32_t borrower = g_borrower_tid[i].load(std::memory_order_acquire);
        // Only an actively borrowed context belongs to the platform thread. An
        // idle borrower sits in host/Java code and will never reach a guest safe
        // point, so the parked lender has to run the handler instead.
        if (borrower != 0 && g_borrower_guest_depth[i].load(std::memory_order_acquire) != 0) {
            return borrower;
        }
        break;
    }
    return tid;
}

}  // namespace

std::uint32_t RouteGuestSignal(std::uint32_t tid, const GuestSignalInfo& signal) {
    if (tid == 0) {
        return 0;
    }
    const std::lock_guard lock(g_context_routing_mutex);
    const std::uint32_t target = RoutedThread(tid);
    if (FindLiveGuestThread(target) == nullptr) {
        return 0;
    }
    RequestSignalForThread(target, signal);
    return target;
}

bool GuestSignalBlocked(std::uint32_t tid, int signal) {
    const std::lock_guard lock(g_context_routing_mutex);
    return GuestThreadBlocks(RoutedThread(tid), signal);
}

GuestSignalInfo TakeGuestSignalForDelivery(A32Machine& machine) {
    const std::lock_guard lock(g_context_routing_mutex);
    const GuestSignalInfo signal = machine.TakePendingSignal(~machine.BlockedSignals());
    if (signal.signal != 0) {
        machine.BeginSignalDelivery();
    }
    return signal;
}

void FinishGuestSignalDelivery(A32Machine& machine) {
    const std::lock_guard lock(g_context_routing_mutex);
    machine.EndSignalDelivery();
    g_context_routing_cv.notify_all();
}

}  // namespace armbat
