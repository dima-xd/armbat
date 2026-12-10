#pragma once

#include <jni.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace armbat {

class GuestContainer;

// The two directions between the framework and the guest world.
//
// The Java part of an archive runs on the host runtime, but its native methods
// live in the archive's ARMv7 libraries. A host call into guest code arrives
// through a generated arm64 trampoline: one per method, because the runtime binds
// every native method to its own address. A guest call back into the framework
// goes through a JNIEnv table of guest stubs that trap into the host.
//
// The guest cannot hold a host pointer, and the tables make sure it never has to.
class JniBridge {
public:
    explicit JniBridge(GuestContainer& container);
    ~JniBridge();

    JniBridge(const JniBridge&) = delete;
    JniBridge& operator=(const JniBridge&) = delete;

    // Builds the guest-side JNIEnv and JavaVM tables and hooks the trap handler.
    bool Prepare(std::string* error);

    // Registers every Java_* entry point of the mapped libraries as a native
    // method of the class it names. `loader` is the archive's class loader.
    // Problems with individual classes are reported, not fatal: an archive may
    // carry code for SDKs the container does not have.
    std::string RegisterExports(JNIEnv* env, jobject loader);

    // Records that the archive's Java side loaded `library` and binds again,
    // to the classes RegisterExports bound, each Java_* name two libraries
    // export whose binding that changes (GuestContainer::LoadedByJava); every
    // later pass binds them the same way. Called before the library's
    // JNI_OnLoad, so a method that entry registers keeps the code it registered.
    std::string BindSharedExports(JNIEnv* env, const std::string& library);

    // Answers, instead of running, every native method that lives in a library
    // whose path -- or whose method name -- contains one of `libraries`, and
    // reports what it answered.
    //
    // A few archives ship a protection SDK that decides inside its own guest
    // code whether the process is the device it expects and ends the process
    // from there when it is not. Nothing in the container is broken then: an
    // emulated device is exactly what such an SDK refuses. Its Java half,
    // however, sends every decision through a handful of native methods, and the
    // application's own callers cannot tell "the engine ran and found nothing"
    // from "the engine never ran" -- neither produces an event to report. Being
    // answered with zero leaves the SDK's Java half working and its engine out
    // of the picture.
    //
    // Explicit and per archive, never a default: the library names come from the
    // user (see the marker file the launcher reads). This is not emulation of
    // the SDK -- nothing is faked -- it is the container declining to run code
    // whose only product is the death of the process.
    std::string SilenceLibraries(const std::vector<std::string>& libraries);

    // The JNIEnv a guest native method sees, and a JavaVM for JNI_OnLoad.
    std::uint32_t GuestEnv() const;
    std::uint32_t GuestVm() const;

    // The host environment, and the host reference behind a guest object handle.
    // Platform entry points that take a Java object receive one of these handles
    // -- ANativeWindow_fromSurface is the one every Java-based engine calls, and
    // without it the engine never gets a window to draw on -- so only the bridge
    // can turn it back into something the host can use.
    JNIEnv* HostEnvironment() const;
    jobject ResolveGuestObject(std::uint32_t handle) const;

    // A handle the guest keeps for the life of the process, handed over outside
    // any call: ANativeActivity.clazz is exactly one, because the platform
    // keeps a global reference to the activity and the archive calls back into
    // it from every thread long after the handover.
    std::uint32_t KeepObject(JNIEnv* env, jobject object);

    // Drops the local references this host thread made through the bridge. The
    // platform frees them when the thread detaches; a guest thread that runs its
    // own native loop never enters Java, so it has to ask.
    void ReleaseThreadReferences();

    // Drops a throwable the guest left pending before control goes back to the
    // Java half of the process. The guest's native entry points are called from
    // Java, so an exception it raises is still pending on this thread when the
    // entry point returns; CheckJNI ends the process at the first JNI call made
    // with one, and an entry point that has to answer with a value (a report
    // string, the result of a call) cannot make that call at all. `where` names
    // the entry point in the log.
    void DropGuestException(const char* where);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// A guest thread that reached the framework was attached to the Java runtime by
// the first JNI call it made. A host thread that exits while attached leaves the
// runtime waiting for it, so the thread's last act is to detach.
void DetachHostThread();

// The Java VM guest JNI calls are served from. It has to be known before the
// archive's libraries are mapped: their initializers are guest code, and one
// may find the VM through JNI_GetCreatedJavaVMs and call into it right away.
void UseHostVm(JNIEnv* env);

// The bridge of the running container. There is one guest world per process, and
// a platform import that is handed a Java object has no other way to reach the
// tables that give the object meaning.
JniBridge* CurrentJniBridge();

}  // namespace armbat
