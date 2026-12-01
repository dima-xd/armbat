#include <jni.h>

#include <android/log.h>

#include "armbat/log.h"

#include <dlfcn.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "armbat/guest_container.h"
#include "armbat/guest_input.h"
#include "armbat/guest_stdio.h"
#include "armbat/handles.h"
#include "armbat/jni_bridge.h"
#include "armbat/trace.h"

namespace {

std::mutex g_mutex;
std::unique_ptr<armbat::GuestContainer> g_container;

// Whether the archive's native world is up. A touch can only arrive once its
// window exists, and the flag keeps the UI thread out of the container's mutex:
// a lifecycle callback may be running guest code on another thread, and the
// finger must not wait for it.
std::atomic<bool> g_input_live{false};

// The first touch of a launch: a report then says whether the window received
// one at all and in which pixels the archive sees it, which is the first thing
// to check when a title ignores the screen.
std::atomic<bool> g_first_touch{true};

// A zygote child's standard streams go to /dev/null, so guest printf output is
// only visible in logcat if we copy it there ourselves. The sink is installed
// here rather than in the launch path because every guest write goes through it.
void InstallLogSink() {
    static std::once_flag installed;
    std::call_once(installed, [] {
        armbat::SetStdioSink([](int fd, std::string_view text) {
            armbat::LogText(fd == 2 ? armbat::LogLevel::Error : armbat::LogLevel::Info, "Guest",
                            text);
        });
    });
}
std::string g_archive;
std::string g_cache;
std::string g_loaded;
std::string g_last_report;

// The class loader the libraries' natives are bound to. A different one means a
// new launch: a fresh DexClassLoader defines the archive's classes again, and
// the libraries have to bind their natives to those classes.
jobject g_bound_loader = nullptr;

// logcat splits on newlines anyway; doing it here keeps one guest line per
// record instead of one giant blob.
void LogLines(const std::string& text) {
    ARMBAT_LOG_TEXT(armbat::LogLevel::Info, "Armbat", text);
}

std::string StringOf(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return {};
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (chars == nullptr) {
        return {};
    }
    std::string text(chars);
    env->ReleaseStringUTFChars(value, chars);
    return text;
}

// Maps every ARMv7 library of the archive once. A second visit would map a
// second copy and run its initializers again.
std::string EnsureLoaded(const std::string& apk, const std::string& cache,
                         std::uint32_t target_sdk, const std::string& data_root,
                         const std::string& obb_root, const std::string& package_name,
                         const std::string& shared_root) {
    if (g_container && apk == g_loaded) {
        return g_last_report;
    }
    if (!g_container) {
        g_container = std::make_unique<armbat::GuestContainer>();
    }
    // Before Start: the kernel's path mapper and the native activity's paths are
    // built from these, and neither is rebuilt once the guest is up.
    g_container->SetGuestStorage(data_root, obb_root, package_name, shared_root);
    std::string error;
    std::string text;
    try {
        if (!g_container->Start(&error)) {
            text = "error: " + error + "\n";
        } else {
            text = g_container->LoadApk(apk, cache, target_sdk, &error);
            g_loaded = error.empty() ? apk : std::string();
        }
    } catch (const std::exception& failure) {
        text = std::string("error: ") + failure.what() + "\n";
    }
    g_last_report = text;
    LogLines(text);
    return text;
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_dev_armbat_GuestNatives_loadArchive(JNIEnv* env, jobject /*self*/, jstring apk_path,
                                         jstring cache_dir, jint target_sdk, jstring data_root,
                                         jstring obb_root, jstring package_name,
                                         jstring shared_root) {
    const std::string apk = StringOf(env, apk_path);
    const std::string cache = StringOf(env, cache_dir);
    if (apk.empty()) {
        return env->NewStringUTF("error: missing APK path\n");
    }

    InstallLogSink();

    const std::lock_guard lock(g_mutex);
    g_archive = apk;
    g_cache = cache;
    const std::string text = EnsureLoaded(
        apk, cache, static_cast<std::uint32_t>(target_sdk < 0 ? 0 : target_sdk),
        StringOf(env, data_root), StringOf(env, obb_root), StringOf(env, package_name),
        StringOf(env, shared_root));
    // Mapping the libraries runs their initializers, which are guest code: a
    // throwable they left pending would abort CheckJNI on the call below.
    if (g_container) {
        g_container->Jni().DropGuestException("before the native entry point returned");
    }
    return env->NewStringUTF(text.c_str());
}

// Services an archive asks the container not to run: one library name (a
// substring of the image's path, e.g. "libguard") per line. See
// JniBridge::SilenceLibraries for why a container would take such a request.
extern "C" JNIEXPORT jstring JNICALL
Java_dev_armbat_GuestNatives_silence(JNIEnv* env, jobject /*self*/, jstring libraries) {
    if (g_container == nullptr) {
        return env->NewStringUTF("silence: nothing loaded\n");
    }
    std::vector<std::string> names;
    const std::string text = StringOf(env, libraries);
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        std::size_t first = text.find_first_not_of(" \t\r", start);
        if (first != std::string::npos && first < end) {
            const std::size_t last = text.find_last_not_of(" \t\r", end - 1);
            names.push_back(text.substr(first, last - first + 1));
        }
        start = end + 1;
    }
    const std::string report = g_container->Jni().SilenceLibraries(names);
    g_container->Jni().DropGuestException("before the native entry point returned");
    return env->NewStringUTF(report.c_str());
}

// Binds the archive's Java_* entry points to its classes. The guest loader is
// the one that defines them, so it is the oracle for class lookup as well.
extern "C" JNIEXPORT jstring JNICALL
Java_dev_armbat_GuestNatives_registerNatives(JNIEnv* env, jobject /*self*/, jobject loader) {
    const std::lock_guard lock(g_mutex);
    if (!g_container) {
        return env->NewStringUTF("natives: nothing loaded\n");
    }
    std::string text;
    try {
        // A relaunch in this process defines the archive's classes again with a
        // new class loader, while the libraries are the same mapped images. Their
        // JNI_OnLoad entries were consumed by the previous launch, so they are
        // put back before the new classes are bound: the entry registers the
        // natives of the class it finds through the loader in use.
        if (g_bound_loader != nullptr && !env->IsSameObject(g_bound_loader, loader)) {
            g_container->RearmOnLoad();
        }
        const auto started = std::chrono::steady_clock::now();
        text = g_container->Jni().RegisterExports(env, loader);
        const auto registered = std::chrono::steady_clock::now();
        ARMBAT_LOG_INFO("Armbat", "startup: natives registered at %lld ms",
            static_cast<long long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(registered - started).count()));
        if (g_bound_loader != nullptr) {
            env->DeleteGlobalRef(g_bound_loader);
        }
        g_bound_loader = env->NewGlobalRef(loader);
    } catch (const std::exception& failure) {
        text = std::string("natives: error: ") + failure.what() + "\n";
    }
    // The archive's own JNI_OnLoad runs when its Java side loads the library,
    // through libraryLoaded below: the platform calls it at that point too.
    if (g_container) {
        g_container->Jni().DropGuestException("before the native entry point returned");
    }
    LogLines(text);
    return env->NewStringUTF(text.c_str());
}

// The archive's Java side has just called System.loadLibrary, which is where
// the platform runs the library's JNI_OnLoad: the entry reads Java state that
// the caller has set up by then (Unity's proxy asks UnityPlayer.currentActivity
// for the archive's own path). The images are already mapped by the container,
// so only the entry is left to run.
//
// This method is reached from inside a guest Java call that may already hold
// g_mutex (an Activity constructor runs under the lifecycle entry), so it must
// not take that mutex. A guest entry may load another library from the same
// thread, hence the recursive one: re-entry is the platform's own behaviour.
// Answers the version the archive returned, or -1 when the library has no
// pending entry (no JNI_OnLoad, or it already ran).
extern "C" JNIEXPORT jint JNICALL
Java_dev_armbat_GuestNatives_libraryLoaded(JNIEnv* env, jobject /*self*/, jstring library) {
    armbat::GuestContainer* container = g_container.get();
    if (container == nullptr) {
        return -1;
    }
    static ARMBAT_LOCKABLE(std::recursive_mutex, mutex);
    const std::lock_guard lock(mutex);
    const std::string name = StringOf(env, library);
    std::uint32_t version = 0;
    if (!container->CallOnLoad(name, &version)) {
        return -1;
    }
    ARMBAT_LOG_INFO("Armbat", "JNI_OnLoad: %s=0x%08x", name.c_str(), version);
    if (version == 0) {
        // The platform fails System.loadLibrary when the entry refuses, and the
        // archive's own catch decides what to do with that.
        jclass error = env->FindClass("java/lang/UnsatisfiedLinkError");
        if (error != nullptr) {
            const std::string message = "JNI_OnLoad failed in " + name;
            env->ThrowNew(error, message.c_str());
            env->DeleteLocalRef(error);
        }
        return 0;
    }
    return static_cast<jint>(version);
}

// System.load for guest code. A protector unpacks its stub into the
// application's data directory and loads it by absolute path; this process's
// linker cannot map an ARMv7 image, so the guest's own linker maps it here and
// the platform's System.load never sees it. Reached from a guest Java call that
// may already hold g_mutex (an Activity constructor runs under the lifecycle
// entry), so it must not take that mutex, exactly like libraryLoaded.
//
// Answers null when the guest's linker took the file, an empty string when the
// file is not an ARMv7 image and the platform should answer instead, and the
// linker's reason otherwise.
extern "C" JNIEXPORT jstring JNICALL
Java_dev_armbat_GuestNatives_loadFromPath(JNIEnv* env, jobject /*self*/, jstring path) {
    armbat::GuestContainer* container = g_container.get();
    if (container == nullptr) {
        return env->NewStringUTF("no guest world");
    }
    static ARMBAT_LOCKABLE(std::recursive_mutex, mutex);
    const std::lock_guard lock(mutex);
    const std::string file = StringOf(env, path);
    std::string reason;
    const armbat::GuestContainer::LoadResult result = container->LoadGuestLibrary(file, &reason);
    if (result == armbat::GuestContainer::LoadResult::NotGuestImage) {
        // The Java side lets the platform's System.load speak: it names the
        // file's own problem (a 64-bit image, a missing file) better than the
        // container can.
        return env->NewStringUTF("");
    }
    if (result == armbat::GuestContainer::LoadResult::Failed) {
        return env->NewStringUTF(reason.c_str());
    }
    // The platform runs JNI_OnLoad as part of System.load; the entry binds the
    // library's natives to the classes of the loader in use.
    std::uint32_t version = 0;
    if (container->CallOnLoad(file, &version)) {
        ARMBAT_LOG_INFO("Armbat", "JNI_OnLoad: %s=0x%08x", file.c_str(), version);
        if (version == 0) {
            jclass error = env->FindClass("java/lang/UnsatisfiedLinkError");
            if (error != nullptr) {
                const std::string message = "JNI_OnLoad failed in " + file;
                env->ThrowNew(error, message.c_str());
                env->DeleteLocalRef(error);
            }
            return nullptr;
        }
    }
    // The image's Java_* entry points are in the container's list now; bind
    // them, and everything the classes of this loader already answered for, the
    // same way the launch binds an archive library.
    if (g_bound_loader != nullptr) {
        const std::string text = container->Jni().RegisterExports(env, g_bound_loader);
        LogLines(text);
    }
    container->Jni().DropGuestException("after a library the archive loaded at run time");
    return nullptr;
}

// The archive's Java activity, handed over before onCreate. ANativeActivity.clazz
// is a global reference the platform makes before it calls the native entry
// point, and an archive that forwards its input to the Java side reads it on
// every touch: Unity's forwardMotionEventToDalvik looks mUnityPlayer up through
// it and drops the event when the field cannot be reached.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_activity(JNIEnv* env, jobject /*self*/, jobject activity) {
    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started() || activity == nullptr) {
        return;
    }
    g_container->SetActivityObject(g_container->Jni().KeepObject(env, activity));
}

// Called by the container's stand-in for android.app.NativeActivity once the
// guest's Java part has reached onCreate. This is where the archive's own
// ANativeActivity_onCreate will run, under the JIT, with the surface and the
// asset manager the container hands it.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_create(JNIEnv* env, jobject /*self*/, jobject /*surface*/) {
    const std::lock_guard lock(g_mutex);
    ARMBAT_LOG_INFO("Armbat", "guest native activity requested");
    if (g_container == nullptr || !g_container->Started()) {
        ARMBAT_LOG_ERROR("Armbat", "native activity: no container");
        return;
    }
    const std::string report = g_container->StartNativeActivity(std::string());
    LogLines(report);
    g_input_live.store(true, std::memory_order_relaxed);
}

// The host window behind the guest's surface. ANativeWindow_fromSurface is the
// platform's own way in, and it keeps the surface's lifetime in the framework's
// hands instead of the container's. A handle holds one reference to its window:
// the one taken when the window was registered, given back when the surface is
// gone, so a pause/resume cycle does not leave a buffer queue behind.
namespace {

using WindowFromSurface = void* (*)(JNIEnv*, jobject);

WindowFromSurface WindowFromSurfaceEntry() {
    static const auto entry = [] {
        void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        return library != nullptr
                   ? reinterpret_cast<WindowFromSurface>(::dlsym(library, "ANativeWindow_fromSurface"))
                   : nullptr;
    }();
    return entry;
}

void ReleaseWindow(void* window) {
    using Release = void (*)(void*);
    static const auto release = [] {
        void* library = ::dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        return library != nullptr
                   ? reinterpret_cast<Release>(::dlsym(library, "ANativeWindow_release"))
                   : nullptr;
    }();
    if (window != nullptr && release != nullptr) {
        release(window);
    }
}

// The window the current surface produced and whether its reference is the
// container's to give back. A window the archive asked for itself is already in
// the handle table with the archive's reference, and the container must not
// release that one.
void* g_window = nullptr;
bool g_window_owned = false;

}  // namespace

extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_windowCreated(JNIEnv* env, jobject /*self*/, jobject surface) {
    const WindowFromSurface from_surface = WindowFromSurfaceEntry();

    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started()) {
        return;
    }
    void* window = (surface != nullptr && from_surface != nullptr)
                       ? from_surface(env, surface)
                       : nullptr;
    ARMBAT_LOG_INFO("Armbat", "guest window: %p", window);
    g_window_owned = window != nullptr && armbat::FindHostHandle(window) == 0;
    if (!g_window_owned) {
        ReleaseWindow(window);
    }
    g_window = window;
    LogLines(g_container->SetNativeWindow(window));
}

extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_windowDestroyed(JNIEnv*, jobject /*self*/) {
    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started()) {
        return;
    }
    // The archive is told first: onNativeWindowDestroyed is the last call that
    // may still name the window.
    LogLines(g_container->SetNativeWindow(nullptr));
    if (g_window_owned) {
        ReleaseWindow(g_window);
    }
    g_window_owned = false;
    g_window = nullptr;
}

// The window the archive draws into was re-laid out: its surface has a new
// size. The platform tells the activity that its window was resized and that it
// needs a redraw, and an engine that lays out from the callback -- rather than
// asking EGL for the surface size every frame -- only learns about a rotation
// this way.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_windowResized(JNIEnv*, jobject /*self*/) {
    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started()) {
        return;
    }
    LogLines(g_container->ResizeNativeWindow());
}

// A native activity reads its touches from the window's input queue, and the
// platform hands that queue over when the window becomes active -- whatever
// view the archive chose to put in it. The stand-in for android.app.NativeActivity
// delivers it with the surface it hands over; this entry is for an archive that
// installs its own surface and never names one to the container.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_inputQueue(JNIEnv*, jobject /*self*/) {
    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started()) {
        return;
    }
    LogLines(g_container->SetNativeInputQueue());
}

namespace {

// MotionEvent's accessors, looked up once. Touches arrive up to 120 times a
// second and each one crosses JNI a dozen times, so the lookups cannot repeat.
struct MotionAccessors {
    jmethodID action = nullptr;
    jmethodID pointer_count = nullptr;
    jmethodID pointer_id = nullptr;
    jmethodID x = nullptr;
    jmethodID y = nullptr;
    jmethodID raw_x = nullptr;
    jmethodID raw_y = nullptr;
    jmethodID pressure = nullptr;
    jmethodID size = nullptr;
    jmethodID tool_type = nullptr;
    jmethodID source = nullptr;
    jmethodID device_id = nullptr;
    jmethodID meta_state = nullptr;
    jmethodID flags = nullptr;
    jmethodID edge_flags = nullptr;
    jmethodID down_time = nullptr;
    jmethodID event_time = nullptr;
};

const MotionAccessors& Accessors(JNIEnv* env, jobject event) {
    static MotionAccessors accessors;
    if (accessors.pointer_count != nullptr) {
        return accessors;
    }
    jclass type = env->GetObjectClass(event);
    if (type == nullptr) {
        return accessors;
    }
    accessors.action = env->GetMethodID(type, "getAction", "()I");
    accessors.pointer_count = env->GetMethodID(type, "getPointerCount", "()I");
    accessors.pointer_id = env->GetMethodID(type, "getPointerId", "(I)I");
    accessors.x = env->GetMethodID(type, "getX", "(I)F");
    accessors.y = env->GetMethodID(type, "getY", "(I)F");
    accessors.raw_x = env->GetMethodID(type, "getRawX", "(I)F");
    accessors.raw_y = env->GetMethodID(type, "getRawY", "(I)F");
    accessors.pressure = env->GetMethodID(type, "getPressure", "(I)F");
    accessors.size = env->GetMethodID(type, "getSize", "(I)F");
    accessors.tool_type = env->GetMethodID(type, "getToolType", "(I)I");
    accessors.source = env->GetMethodID(type, "getSource", "()I");
    accessors.device_id = env->GetMethodID(type, "getDeviceId", "()I");
    accessors.meta_state = env->GetMethodID(type, "getMetaState", "()I");
    accessors.flags = env->GetMethodID(type, "getFlags", "()I");
    accessors.edge_flags = env->GetMethodID(type, "getEdgeFlags", "()I");
    accessors.down_time = env->GetMethodID(type, "getDownTime", "()J");
    accessors.event_time = env->GetMethodID(type, "getEventTime", "()J");
    env->DeleteLocalRef(type);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return accessors;
}

// KeyEvent's accessors, looked up once: the ids stay valid for the life of the
// process and a back press must not repeat ten JNI lookups.
struct KeyAccessors {
    jmethodID action = nullptr;
    jmethodID key_code = nullptr;
    jmethodID meta_state = nullptr;
    jmethodID repeat_count = nullptr;
    jmethodID source = nullptr;
    jmethodID device_id = nullptr;
    jmethodID flags = nullptr;
    jmethodID scan_code = nullptr;
    jmethodID down_time = nullptr;
    jmethodID event_time = nullptr;
};

const KeyAccessors& AccessorsForKey(JNIEnv* env, jobject event) {
    static KeyAccessors accessors;
    if (accessors.key_code != nullptr) {
        return accessors;
    }
    jclass type = env->GetObjectClass(event);
    if (type == nullptr) {
        return accessors;
    }
    accessors.action = env->GetMethodID(type, "getAction", "()I");
    accessors.key_code = env->GetMethodID(type, "getKeyCode", "()I");
    accessors.meta_state = env->GetMethodID(type, "getMetaState", "()I");
    accessors.repeat_count = env->GetMethodID(type, "getRepeatCount", "()I");
    accessors.source = env->GetMethodID(type, "getSource", "()I");
    accessors.device_id = env->GetMethodID(type, "getDeviceId", "()I");
    accessors.flags = env->GetMethodID(type, "getFlags", "()I");
    accessors.scan_code = env->GetMethodID(type, "getScanCode", "()I");
    accessors.down_time = env->GetMethodID(type, "getDownTime", "()J");
    accessors.event_time = env->GetMethodID(type, "getEventTime", "()J");
    env->DeleteLocalRef(type);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return accessors;
}

}  // namespace

// Every touch the guest's window receives, already translated into the
// archive's own pixels by the guest frame. A native activity reads its input
// through AInputQueue, never through the view it drew on, so the event is
// queued there and the archive's own loop picks it up -- the same path the
// platform gives a native activity on a device.
//
// Answers true when the event went to the queue. An archive that has not taken
// the queue is an ordinary Java window: the frame then offers the event to its
// activity, which dispatches it to the views.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_armbat_GuestNatives_touch(JNIEnv* env, jobject /*self*/, jobject event) {
    if (event == nullptr || !g_input_live.load(std::memory_order_relaxed)) {
        return JNI_FALSE;
    }
    if (armbat::GuestInputQueue::Instance().ReadFd() < 0) {
        return JNI_FALSE;
    }
    const MotionAccessors& methods = Accessors(env, event);
    if (methods.action == nullptr || methods.x == nullptr || methods.raw_x == nullptr ||
        methods.pointer_count == nullptr) {
        return JNI_FALSE;
    }
    armbat::InputEvent input;
    input.type = 2;  // AINPUT_EVENT_TYPE_MOTION
    input.action = env->CallIntMethod(event, methods.action);
    input.source = env->CallIntMethod(event, methods.source);
    input.device_id = env->CallIntMethod(event, methods.device_id);
    input.meta_state = env->CallIntMethod(event, methods.meta_state);
    input.flags = env->CallIntMethod(event, methods.flags);
    input.edge_flags = env->CallIntMethod(event, methods.edge_flags);
    input.down_time = env->CallLongMethod(event, methods.down_time);
    input.event_time = env->CallLongMethod(event, methods.event_time);
    const jint count = env->CallIntMethod(event, methods.pointer_count);
    for (jint index = 0; index < count && index < 10; ++index) {
        armbat::InputPointer pointer;
        pointer.id = env->CallIntMethod(event, methods.pointer_id, index);
        pointer.x = env->CallFloatMethod(event, methods.x, index);
        pointer.y = env->CallFloatMethod(event, methods.y, index);
        // A native activity whose window covers the display sees raw and local
        // coordinates in the same space; the guest's window is the whole virtual
        // screen, so they agree here as well. The event's own raw coordinates
        // describe the phone and are of no use to the guest: forwarding them
        // made every position outside the letterbox land somewhere else.
        pointer.raw_x = pointer.x;
        pointer.raw_y = pointer.y;
        pointer.pressure = env->CallFloatMethod(event, methods.pressure, index);
        pointer.size = env->CallFloatMethod(event, methods.size, index);
        if (methods.tool_type != nullptr) {
            pointer.tool_type = env->CallIntMethod(event, methods.tool_type, index);
        }
        input.pointers.push_back(pointer);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return JNI_FALSE;
    }
    if (input.pointers.empty()) {
        return JNI_FALSE;
    }
    if (g_first_touch.exchange(false, std::memory_order_relaxed)) {
        ARMBAT_LOG_INFO("Armbat", "input: first touch action=%d pointers=%d x=%.1f y=%.1f",
                        static_cast<int>(input.action),
                        static_cast<int>(input.pointers.size()), input.pointers[0].x,
                        input.pointers[0].y);
    }
    // The archive took the queue and reads it on its own thread; the event is
    // now the queue's, and the Java view tree is not offered it again. The
    // archive reaches Java with the copy it dispatches itself, which is what
    // the platform does for a window that took its input queue.
    return armbat::GuestInputQueue::Instance().Push(std::move(input)) ? JNI_TRUE : JNI_FALSE;
}

// One key the guest's window received. A native activity reads every key
// through AInputQueue: the platform's NativeActivity takes its window's input
// queue, so neither the view tree nor the activity's own dispatchKeyEvent sees
// a key the archive's native loop is waiting for. The event is queued as
// AINPUT_EVENT_TYPE_KEY and reaches the archive through the AKeyEvent family,
// in the shape a device gives it.
//
// Answers true when the event went to the queue. An archive without a native
// input loop is an ordinary Java window, and the caller delivers the key to its
// activity instead.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_armbat_GuestNatives_key(JNIEnv* env, jobject /*self*/, jobject event) {
    if (event == nullptr || !g_input_live.load(std::memory_order_relaxed)) {
        return JNI_FALSE;
    }
    if (armbat::GuestInputQueue::Instance().ReadFd() < 0) {
        return JNI_FALSE;
    }
    const KeyAccessors& methods = AccessorsForKey(env, event);
    if (methods.action == nullptr || methods.key_code == nullptr ||
        methods.event_time == nullptr) {
        return JNI_FALSE;
    }
    armbat::InputEvent input;
    input.type = 1;  // AINPUT_EVENT_TYPE_KEY
    input.action = env->CallIntMethod(event, methods.action);
    input.key_code = env->CallIntMethod(event, methods.key_code);
    input.meta_state = env->CallIntMethod(event, methods.meta_state);
    input.repeat_count = env->CallIntMethod(event, methods.repeat_count);
    input.source = env->CallIntMethod(event, methods.source);
    input.device_id = env->CallIntMethod(event, methods.device_id);
    input.flags = env->CallIntMethod(event, methods.flags);
    input.scan_code = env->CallIntMethod(event, methods.scan_code);
    input.down_time = env->CallLongMethod(event, methods.down_time);
    input.event_time = env->CallLongMethod(event, methods.event_time);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return JNI_FALSE;
    }
    return armbat::GuestInputQueue::Instance().Push(std::move(input)) ? JNI_TRUE : JNI_FALSE;
}

// Android's activity lifecycle, forwarded to the archive's callbacks in the
// order the platform sends them.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_lifecycle(JNIEnv* env, jobject /*self*/, jint event) {
    const std::lock_guard lock(g_mutex);
    if (g_container == nullptr || !g_container->Started()) {
        return;
    }
    if (event == 6) {
        // onWindowFocusChanged takes a boolean.
        LogLines(g_container->NotifyNative(6, 1, true));
    } else if (event >= 0 && event <= 5) {
        LogLines(g_container->NotifyNative(event, 0, false));
    } else {
        ARMBAT_LOG_INFO("Armbat", "lifecycle: unknown event %d",
                            static_cast<int>(event));
    }
    (void)env;
}

namespace {

// Writes a reference field the platform would normally have set on an Activity.
//
// The platform denies reflection on these fields to a caller that targets a
// current SDK (max-target-o). The write is therefore made from a thread
// attached to the VM: ART builds a JNI access context from the first Java frame
// on the stack and treats a thread without one as trusted, which the non-SDK
// policy lets through. Called from a class of this application the same lookup
// and write are denied.
bool WriteTrustedField(JNIEnv* env, jobject target, const char* name, const char* signature,
                       jobject value) {
    if (target == nullptr || value == nullptr) {
        return false;
    }
    JavaVM* vm = nullptr;
    if (env->GetJavaVM(&vm) != JNI_OK) {
        return false;
    }
    jclass target_class = env->GetObjectClass(target);
    if (target_class == nullptr) {
        return false;
    }
    auto target_class_ref = static_cast<jclass>(env->NewGlobalRef(target_class));
    jobject target_ref = env->NewGlobalRef(target);
    jobject value_ref = env->NewGlobalRef(value);
    env->DeleteLocalRef(target_class);
    std::atomic<bool> written{false};
    std::thread worker([&] {
        JNIEnv* worker_env = nullptr;
        if (vm->AttachCurrentThreadAsDaemon(&worker_env, nullptr) != JNI_OK) {
            return;
        }
        jfieldID field = worker_env->GetFieldID(target_class_ref, name, signature);
        if (field != nullptr) {
            worker_env->SetObjectField(target_ref, field, value_ref);
            written = worker_env->ExceptionCheck() == JNI_FALSE;
        }
        if (worker_env->ExceptionCheck()) {
            worker_env->ExceptionDescribe();
            worker_env->ExceptionClear();
        }
        vm->DetachCurrentThread();
    });
    worker.join();
    env->DeleteGlobalRef(value_ref);
    env->DeleteGlobalRef(target_ref);
    env->DeleteGlobalRef(target_class_ref);
    return written;
}

// Reads the range the kernel reports as this process's argv strings. Fields 48
// and 49 of /proc/self/stat are arg_start and arg_end; both follow the comm in
// parentheses and are counted from field 3, the state.
bool ReadArgumentRange(uintptr_t* start, uintptr_t* end) {
    std::FILE* stat = std::fopen("/proc/self/stat", "re");
    if (stat == nullptr) {
        return false;
    }
    char line[1024];
    const char* text = std::fgets(line, sizeof(line), stat);
    std::fclose(stat);
    if (text == nullptr) {
        return false;
    }
    // The comm may itself contain spaces and parentheses, so only the last ')'
    // separates it from the numeric fields.
    const char* cursor = std::strrchr(text, ')');
    if (cursor == nullptr) {
        return false;
    }
    ++cursor;
    uintptr_t found[2] = {};
    int field = 3;
    while (field <= 49 && *cursor != '\0' && *cursor != '\n') {
        while (*cursor == ' ') {
            ++cursor;
        }
        const char* token = cursor;
        while (*cursor != '\0' && *cursor != ' ' && *cursor != '\n') {
            ++cursor;
        }
        if (field == 48 || field == 49) {
            uintptr_t value = 0;
            for (const char* digit = token; digit < cursor; ++digit) {
                if (*digit < '0' || *digit > '9') {
                    return false;
                }
                value = value * 10 + static_cast<uintptr_t>(*digit - '0');
            }
            found[field - 48] = value;
        }
        ++field;
    }
    if (found[0] == 0 || found[1] <= found[0]) {
        return false;
    }
    *start = found[0];
    *end = found[1];
    return true;
}

// Writes the name over the argv strings and pads the rest with zeroes, which is
// how Android itself renames a process: /proc/self/cmdline answers with that
// range up to the first zero. Guest code that reads the file to learn which of
// its processes it runs in then sees the name the archive's manifest declares,
// although the container hosts every component in one process.
bool WriteProcessName(const char* name) {
    uintptr_t start = 0;
    uintptr_t end = 0;
    if (!ReadArgumentRange(&start, &end)) {
        return false;
    }
    const size_t room = static_cast<size_t>(end - start);
    const size_t length = std::strlen(name);
    if (length == 0 || length >= room) {
        return false;
    }
    char* argv = reinterpret_cast<char*>(start);
    std::memset(argv, 0, room);
    std::memcpy(argv, name, length);
    return true;
}

}  // namespace

// Writes Activity.mUiThread.
//
// Activity.runOnUiThread compares against it: with the field null every
// runOnUiThread only posts. Work an archive queues from onCreate then lands
// after onResume, and an archive that resumes with what that work was supposed
// to publish dies there -- Jetpack Joyride's Facebook client dereferences the
// singleton its posted runnable creates.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_armbat_GuestNatives_setActivityUiThread(JNIEnv* env, jclass /*self*/, jobject activity,
                                                 jobject thread) {
    return WriteTrustedField(env, activity, "mUiThread", "Ljava/lang/Thread;", thread)
               ? JNI_TRUE
               : JNI_FALSE;
}

// Writes Activity.mParent, which is what makes an archive's activity a child of
// the container's one.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_armbat_GuestNatives_setActivityParent(JNIEnv* env, jclass /*self*/, jobject activity,
                                               jobject parent) {
    return WriteTrustedField(env, activity, "mParent", "Landroid/app/Activity;", parent)
               ? JNI_TRUE
               : JNI_FALSE;
}

// Gives this process the name the archive declared for the component the
// container hosts. Answers false when the kernel's argv area is missing or too
// small for the name, and the process keeps the container's own name.
extern "C" JNIEXPORT jboolean JNICALL
Java_dev_armbat_GuestNatives_setProcessName(JNIEnv* env, jclass /*self*/, jstring name) {
    if (name == nullptr) {
        return JNI_FALSE;
    }
    const char* text = env->GetStringUTFChars(name, nullptr);
    if (text == nullptr) {
        return JNI_FALSE;
    }
    const bool written = WriteProcessName(text);
    env->ReleaseStringUTFChars(name, text);
    return written ? JNI_TRUE : JNI_FALSE;
}

// The archive's own network switch. The guest's sockets are answered by this
// process, so one application can be kept offline without touching the device:
// the platform's resolver and every public peer fail as if the interface had no
// route, while loopback keeps working.
extern "C" JNIEXPORT void JNICALL
Java_dev_armbat_GuestNatives_network(JNIEnv* /*env*/, jclass /*self*/, jboolean enabled) {
    armbat::SetGuestNetworkEnabled(enabled == JNI_TRUE);
}

