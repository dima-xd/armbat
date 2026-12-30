#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace armbat {

class A32Machine;
class Elf32Loader;
class GuestArena;
class GuestHeap;
class HleRegistry;
class DynamicLoader;
class JniBridge;
struct GuestSignalInfo;

// Routes a thread-directed guest signal to the thread that can answer it.
// A platform thread borrows a parked lender's TLS and stack to run guest code;
// while it is inside that call the signal belongs to the borrower, and while the
// borrower is outside guest code it belongs to the parked lender, whose own guest
// thread can still run the handler. Returns the host tid to wake, or 0 when no
// live machine owns the target.
std::uint32_t RouteGuestSignal(std::uint32_t tid, const GuestSignalInfo& signal);

// Whether the thread a signal for `tid` goes to blocks it. The signal then waits
// there, also when its default action would end the process.
bool GuestSignalBlocked(std::uint32_t tid, int signal);

// Takes one deliverable signal from a machine and marks its handler as in flight.
// Signal 0 when none is queued. The two functions hold the context routing lock so a
// borrower cannot enter the guest between taking the bit and starting the handler.
GuestSignalInfo TakeGuestSignalForDelivery(A32Machine& machine);
void FinishGuestSignalDelivery(A32Machine& machine);

// One guest world for one application: the arena, the machine and the HLE
// subsystems that its libraries can reach while being mapped and initialized.
//
// The shell keeps one instance for the life of the process; the headless tool
// creates one per run. Nothing here is global, so both are honest users of the
// same class.
// The archive's own network switch. Set before Start(); the kernel reads it
// when it is built and answers the guest's sockets accordingly.
void SetGuestNetworkEnabled(bool enabled);

// Whether the archive declares itself an S3TC edition. Call before it starts.
void SetGuestS3tcTextures(bool declared);

class GuestContainer {
public:
    GuestContainer();
    ~GuestContainer();

    GuestContainer(const GuestContainer&) = delete;
    GuestContainer& operator=(const GuestContainer&) = delete;

    // Reserves the arena and wires the heap, libc, stdio, pthreads, the kernel
    // and the dynamic loader. Idempotent.
    bool Start(std::string* error);
    bool Started() const;

    // Indexes every ARMv7 library of the APK and returns the report. Nothing is
    // mapped here: an archive's initializers run when its Java side asks for the
    // library, exactly as they do on a device. `target_sdk` is the archive's
    // targetSdkVersion, which the guest's linker needs to enable the legacy
    // behaviour the application was built against.
    std::string LoadApk(const std::string& apk_path, const std::string& cache_dir,
                        std::uint32_t target_sdk, std::string* error);

    // The guest world, for the JNI bridge: it has to call into the mapped
    // libraries, resolve their exported JNI entry points and use the same HLE
    // table and heap the guest does.
    A32Machine& Machine();
    GuestArena& Arena();
    GuestHeap& Heap();
    HleRegistry& Imports();
    DynamicLoader& Modules();
    // Runs the JNI_OnLoad of the mapped library the archive's Java side is
    // loading, named as System.loadLibrary names it ("unity"), as the file does
    // ("libunity.so"), or by the path System.load was given (NamesLibrary).
    // The platform calls the entry at that point, not at map time: a library
    // reads the Java state its own caller has set up by then. Answers false
    // when no entry is pending -- the library has none, or it already ran --
    // and stores the version the entry returned otherwise.
    // It needs the archive's class loader, so it must follow RegisterExports.
    bool CallOnLoad(const std::string& library, std::uint32_t* version);

    Elf32Loader& Loader();
    JniBridge& Jni();

    // What happened to a file the archive handed to System.load at run time.
    enum class LoadResult {
        // The guest's linker mapped it; its JNI_OnLoad is pending and its
        // Java_* entry points are in BionicExports.
        Loaded,
        // Not an ARMv7 image: the platform's own System.load has to answer.
        NotGuestImage,
        // An ARMv7 image the guest's linker refused; `error` says why.
        Failed,
    };

    // Maps an ARMv7 image the archive wrote into its data directory after it
    // started, the way System.load does on a device. A protector unpacks its
    // own stub that way, and the process's linker cannot map a 32-bit image.
    // The library is remembered so a later launch can run its JNI_OnLoad again.
    LoadResult LoadGuestLibrary(const std::string& path, std::string* error);

    // Maps one library the APK shipped, named as System.loadLibrary names it
    // ("GameMain"), by its file ("libGameMain.so") or by its soname, running
    // its dependencies first and then its own initializers at the moment the
    // guest's Java asks for it. Answers false with an empty `error` when the
    // archive has no such library, and with the reason when mapping failed.
    bool LoadArchiveLibrary(const std::string& name, std::string* error);

    // Re-arms the JNI_OnLoad of every library the guest has mapped. A new
    // launch defines the archive's Java classes again with a fresh class
    // loader, and each library has to bind its natives to those classes; the
    // entries were consumed by the previous launch, so they are put back.
    void RearmOnLoad();

    // A Java_* entry point of a library the guest's own linker loaded. On the
    // bionic path the HLE loader's module list stays empty, so the JNI bridge
    // reads the entry points from here instead.
    struct GuestExport {
        std::string symbol;
        std::uint32_t address;
    };
    std::vector<GuestExport> BionicExports() const;

    // Records that the archive's Java side loaded `library`, a name through
    // System.loadLibrary or a path through System.load (NamesLibrary picks the
    // image). ART looks a native up only from libraries loaded that way, so
    // each Java_* name two guest libraries export binds where
    // ResolveLoadedNative finds it among them. Answers the names whose binding
    // this load changed, with the address each binds to now. Callers hold
    // java.lang.Runtime's monitor, as the platform's loads do, so one load at a
    // time changes the bindings.
    std::vector<GuestExport> LoadedByJava(const std::string& library);

    // Whether `entry`'s name binds to another address (see LoadedByJava).
    bool Shadowed(const GuestExport& entry) const;

    // Builds the guest's ANativeActivity and calls the archive's
    // ANativeActivity_onCreate. The activity's paths point into `data_path`.
    std::string StartNativeActivity(const std::string& data_path);

    // The guest's own folders on the shared storage: the stand-ins for
    // /data/data/<package>, /sdcard/Android/data/<package> and
    // /sdcard/Android/obb/<package>, the package the archive was built as, and
    // the folder the guest sees as its /sdcard. Set before LoadApk; both the
    // kernel's path mapper and the native activity's paths are built from them.
    void SetGuestStorage(const std::string& data_root, const std::string& external_root,
                         const std::string& obb_root, const std::string& package_name,
                         const std::string& shared_root);

    // The activity object the archive calls back into. ANativeActivity.clazz is
    // a global reference the platform makes before onCreate, and an archive that
    // forwards its own input to the Java side (Unity with
    // ForwardNativeEventsToDalvik) reads it on every touch.
    void SetActivityObject(std::uint32_t handle);

    // Delivers one ANativeActivity callback. `has_argument` says whether the
    // callback takes a second parameter (a window, an input queue, a rect).
    std::string NotifyNative(int index, std::uint32_t argument, bool has_argument);

    // The host window behind the guest's surface: registered, then announced to
    // the archive as onNativeWindowCreated. Null announces its destruction.
    std::string SetNativeWindow(void* window);

    // The queue the archive reads its touches from. The platform hands it over
    // when the activity's window becomes active, not when a view is created:
    // an archive is free to install its own surface and never touch ours. It is
    // therefore delivered with every window, and once on its own for an archive
    // whose window never reaches the container.
    std::string SetNativeInputQueue();

    // The window the archive was handed changed its size: the activity is told
    // it was resized and that it needs to redraw, in the platform's order.
    std::string ResizeNativeWindow();

    // The window asks for a redraw without a resize.
    std::string RedrawNativeWindow();

    // "libminecraftpe.so+0x12345 in SomeSymbol", for crash reports.
    std::string DescribeAddress(std::uint32_t address) const;

    // The host path behind a guest path, by the same table the syscalls use.
    // Java code inside the guest constructs the paths a device uses
    // (/data/data/<package>, /data/app/<package>-<n>/lib/arm) and hands them to
    // the framework, which stats them on the host: without this they name
    // directories that do not exist and a guest sees an empty world there.
    std::string MapPath(const std::string& guest_path) const;

    // Runs a guest entry point that a platform thread reached, on a guest
    // context attached to that very thread, and returns its answer in `result`
    // (r0) and `result_high` (r1, the high half of a long). The thread is the
    // same one, so Java code the guest calls back into still runs on the thread
    // Android expects; what is lent to it is a guest stack and a guest TLS
    // block. False when no context is available, which leaves the call to the
    // caller.
    bool RunOnGuestThread(std::uint32_t entry, const std::vector<std::uint32_t>& args,
                          std::uint32_t* result, std::uint32_t* result_high);

private:
    struct Impl;
    bool LoadArchiveLibraryAt(std::size_t index, std::string* error);
    std::unique_ptr<Impl> impl_;
};

}  // namespace armbat
