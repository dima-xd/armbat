#include "armbat/jni_bridge.h"

#include <android/log.h>

#include "armbat/log.h"
#include <unistd.h>

#include <atomic>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/debug_core.h"
#include "armbat/deferred_releases.h"
#include "armbat/dynamic_loader.h"
#include "armbat/elf32_loader.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_container.h"
#include "armbat/guest_heap.h"
#include "armbat/guest_kernel.h"
#include "armbat/guest_modules.h"
#include "armbat/guest_pthread.h"
#include "armbat/hle.h"
#include "armbat/trace.h"

namespace armbat {
namespace {

// Trap numbers used by the guest-side JNI tables. The HLE registry owns the low
// numbers; everything above this base is the bridge.
constexpr std::uint32_t kJniEnvBase = 0x8000;
constexpr std::uint32_t kJniVmBase = 0x9000;

constexpr std::uint32_t kJniTableSize = 240;

// One trampoline occupies a page of its own. A slot that shares a page with an
// already registered one cannot be written without taking the execute
// permission away from that neighbour, and a thread that calls it in that window
// faults. One page per slot costs address space (the pool is never touched beyond
// the slots that are used) and makes every publication a page of its own.
constexpr std::size_t kTrampolineStride = 4096;
// The pool does not grow, so it has to fit the greediest guest: the Google Play
// Games C++ SDK alone registers about a thousand natives. Running out used to put
// a null function pointer in the table, which the guest then called and faulted
// at 0xdead100f; now it costs a line in the log and one unregistered method.
constexpr std::size_t kTrampolineCount = 2048;

JavaVM* g_vm = nullptr;

// The bridge the container created. Platform imports are registered on the
// container's registry, not on the bridge, and they need the bridge's object
// tables to make sense of a Java reference the guest is holding.
std::atomic<JniBridge*> g_bridge{nullptr};

struct PendingRef {
    std::uint32_t handle = 0;
    // A slot can be freed by the guest and handed out again inside the same
    // native call; the generation tells the two apart.
    std::uint32_t generation = 0;
    // Whether the guest owns this reference (NewGlobalRef) or the call does.
    bool guest_owned = false;
};

// Handles the bridge hands out while one native call runs. They are the guest's
// local references: they die when that call returns, as they would in a real
// JNI frame. Each entry is a handle index; the stack nests because a Java
// method the guest called can call back into another native.
thread_local std::vector<std::vector<PendingRef>> g_local_frames;

// The handle a native just returned. Its reference has to outlive the native
// call itself -- ART turns it into a Java value after the call returns -- so it
// is released when this thread enters the next native call.
thread_local PendingRef g_deferred_return;

// Handles this thread made on the guest's behalf. A guest thread that runs its
// own native loop never enters Java, so no frame ever returns to release them,
// and an archive that decodes its images through Java hands out a pixel array
// per file. The platform drops a thread's local references when the thread
// detaches; DetachHostThread asks the bridge to do the same, which is the only
// thing that gives an image loader's memory back.
thread_local std::vector<std::uint32_t> g_thread_refs;

// How many deleted references stay alive until the call returns. One covers
// delete-then-return; the rest is slack for code that touches a reference a
// few calls after deleting it, while keeping a thread's share of ART's 51200
// global references small.
constexpr std::size_t kDeferredDeletes = 256;

// Every entry is also on the list of the frame it was deleted in, which
// releases whatever is left of it when that frame ends.
thread_local DeferredReleases<PendingRef> g_deleted_refs{kDeferredDeletes};

void Log(const std::string& line) {
    ARMBAT_LOG_TEXT(LogLevel::Info, "Armbat", line);
}

JNIEnv* HostEnv() {
    if (g_vm == nullptr) {
        return nullptr;
    }
    JNIEnv* env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_OK) {
        return env;
    }
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
        return nullptr;
    }
    return env;
}

// The archive's own start threshold. A MODE_STREAM track becomes audible only
// when the queued frames reach the start threshold, which defaults to the whole
// buffer: a mixer that primes four periods of getMinBufferSize() is short of it
// whenever the capacity is not a multiple of four frames, so the track never
// starts, the server drops it on the underrun timeout, and the mixer is never
// asked for another block. Lowering the threshold by the remainder keeps the
// buffering the archive asked for and restores the position notifications that
// refill it.
//
// Both the search for the track and the correction live in dev.armbat.GuestAudio:
// finding a field by type is ordinary reflection there, while a hand-built JNI
// walk of java.lang.reflect is slower and easy to get wrong. This file only hands
// the object the guest just called, right after the call returned.
jclass g_audio_helper = nullptr;
jmethodID g_audio_adjust = nullptr;

void ApplyAudioTrackFix(JNIEnv* env, jobject receiver) {
    env->CallStaticVoidMethod(g_audio_helper, g_audio_adjust, receiver);
    if (env->ExceptionCheck()) {
        // The helper guards its own walk; a throwable here would otherwise travel
        // back into the guest call that is already returning.
        env->ExceptionClear();
    }
}
// android.media.MediaFormat keeps each value boxed as whatever put it there,
// and getFloat and getInteger each cast what they find. The platform has moved
// keys between Integer and Float over the years -- frame-rate is the one that
// shows up -- so an engine built against an older platform asks for the type
// that key used to have and gets a ClassCastException instead of a number.
// Unity's video path does this on every title of its era: the exception comes
// back as "AndroidMediaJNI got error", the movie never starts, and the game
// sits on a black screen behind it.
//
// The repair is deliberately narrow. It is reached only by a call that threw,
// and then only when the method is one of those two getters on a MediaFormat
// and the throwable is a ClassCastException. Anything else keeps the throwable
// it had, so a guest that means to catch one still does.
struct MediaFormatGetters {
    jclass format = nullptr;
    jclass class_cast = nullptr;
    jmethodID get_float = nullptr;
    jmethodID get_int = nullptr;
};

// Published once and never replaced. Both classes belong to the framework and
// are never unloaded, so one lookup serves every guest world the process
// starts. Replacing them would not be safe either: RegisterExports also runs
// when the archive loads a library at run time, with its threads live, and one
// of them can be inside the repair holding the references being replaced.
std::atomic<const MediaFormatGetters*> g_media_format{nullptr};

MediaFormatGetters LookUpMediaFormat(JNIEnv* env) {
    MediaFormatGetters found;
    jclass format = env->FindClass("android/media/MediaFormat");
    jclass cast = env->FindClass("java/lang/ClassCastException");
    if (format != nullptr && cast != nullptr) {
        jmethodID as_float = env->GetMethodID(format, "getFloat", "(Ljava/lang/String;)F");
        jmethodID as_int = env->GetMethodID(format, "getInteger", "(Ljava/lang/String;)I");
        if (as_float != nullptr && as_int != nullptr) {
            jclass held_format = static_cast<jclass>(env->NewGlobalRef(format));
            jclass held_cast = static_cast<jclass>(env->NewGlobalRef(cast));
            // Either reference failing leaves the shim off rather than half on.
            if (held_format != nullptr && held_cast != nullptr) {
                found = {held_format, held_cast, as_float, as_int};
            } else {
                if (held_format != nullptr) { env->DeleteGlobalRef(held_format); }
                if (held_cast != nullptr) { env->DeleteGlobalRef(held_cast); }
            }
        }
    }
    if (format != nullptr) {
        env->DeleteLocalRef(format);
    }
    if (cast != nullptr) {
        env->DeleteLocalRef(cast);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return found;
}

// Called from a thread with no throwable in flight, so the comparison at the
// call site is two pointers and needs no JNI of its own. A relaunch, or a
// library the archive loads later, finds the lookup already made: a static's
// initialiser runs once even when two callers arrive together, which they can,
// since the run-time System.load path does not take the launch's lock.
void ResolveMediaFormat(JNIEnv* env) {
    static const MediaFormatGetters getters = LookUpMediaFormat(env);
    if (getters.format != nullptr) {
        g_media_format.store(&getters, std::memory_order_release);
    }
}

// The keys MediaFormat's own documentation gives as an integer or a float, so
// a getter of one type throws on a format built by code that used the other.
// Keeping the list to these means a key whose
// ClassCastException says something real still says it: a format that holds a
// string under a key the archive reads as a number is a bug in the archive,
// and answering it with a number would hide that instead of reporting it.
bool KeyDriftsBetweenTypes(JNIEnv* env, jobject key) {
    if (key == nullptr) {
        return false;
    }
    static constexpr std::array<std::string_view, 4> kDrifting{
        "frame-rate",        // KEY_FRAME_RATE: Integer from MediaExtractor, configure takes either
        "capture-rate",      // KEY_CAPTURE_RATE
        "i-frame-interval",  // KEY_I_FRAME_INTERVAL: Float accepted since 7.1
        "operating-rate",    // KEY_OPERATING_RATE
    };
    const char* text = env->GetStringUTFChars(static_cast<jstring>(key), nullptr);
    if (text == nullptr) {
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        return false;
    }
    const std::string_view name{text};
    const bool drifts = std::find(kDrifting.begin(), kDrifting.end(), name) != kDrifting.end();
    env->ReleaseStringUTFChars(static_cast<jstring>(key), text);
    return drifts;
}

// A float the platform stored for one of those keys has to become the int the
// archive asked for. A cast alone is undefined for a NaN or for anything the
// int cannot hold, so the value is checked first and the original
// ClassCastException is left to stand when it does not fit: a wrong number
// read as a frame rate is worse than the exception the archive already
// handles. The bounds are the two powers of two either side of the range,
// both exactly representable as a float. Inside them the cast truncates
// toward zero, as Java's own Float.intValue() does.
bool FloatFitsInt(jfloat value) {
    constexpr jfloat kBelowMin = -2147483648.0f;  // -2^31, the lowest jint
    constexpr jfloat kAboveMax = 2147483648.0f;   // 2^31, one past the highest
    return std::isfinite(value) && value >= kBelowMin && value < kAboveMax;
}

// Asks the other getter for the same key. Answers true and fills `answer` with
// the word the guest expects, or false with the original throwable still
// pending.
bool RepairMediaFormatGetter(JNIEnv* env, jobject receiver, jmethodID method, jvalue* args,
                             std::uint32_t* answer) {
    const MediaFormatGetters* getters = g_media_format.load(std::memory_order_acquire);
    if (getters == nullptr || args == nullptr ||
        (method != getters->get_float && method != getters->get_int)) {
        return false;
    }
    jthrowable thrown = env->ExceptionOccurred();
    if (thrown == nullptr) {
        return false;
    }
    // Cleared so the calls below are ordinary JNI; put back if nothing helps.
    env->ExceptionClear();
    bool repaired = false;
    if (env->IsInstanceOf(thrown, getters->class_cast) &&
        env->IsInstanceOf(receiver, getters->format) && KeyDriftsBetweenTypes(env, args[0].l)) {
        if (method == getters->get_float) {
            const jint value = env->CallIntMethod(receiver, getters->get_int, args[0].l);
            if (!env->ExceptionCheck()) {
                const auto widened = static_cast<jfloat>(value);
                std::memcpy(answer, &widened, sizeof(*answer));
                repaired = true;
            }
        } else {
            const jfloat value = env->CallFloatMethod(receiver, getters->get_float, args[0].l);
            if (!env->ExceptionCheck() && FloatFitsInt(value)) {
                *answer = static_cast<std::uint32_t>(static_cast<jint>(value));
                repaired = true;
            }
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (repaired && LogAllowed("mediaformat-type", 4)) {
            ARMBAT_LOG_INFO("Armbat", "jni: MediaFormat.%s answered the key's other type",
                            method == getters->get_float ? "getFloat" : "getInteger");
        }
    }
    if (!repaired) {
        env->Throw(thrown);
    }
    env->DeleteLocalRef(thrown);
    return repaired;
}

// Read to the terminator: JNI sets no length limit, and a string cut short
// is silent data loss (a saved Base64 blob that no longer decrypts).
std::string ArgString(HleCall& call, std::uint32_t address) {
    std::string text;
    call.ReadCString(address, text, std::numeric_limits<std::size_t>::max());
    return text;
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

// Class name of a receiver, for the debug tracer. Asking the runtime is the
// only answer that is right for a subclass, and it is only asked on a traced
// call, never on the ordinary path.
std::string ClassNameOf(JNIEnv* env, jobject object) {
    if (object == nullptr) {
        return "?";
    }
    jclass type = env->GetObjectClass(object);
    if (type == nullptr) {
        return "?";
    }
    std::string name;
    jclass class_class = env->GetObjectClass(type);
    if (class_class != nullptr) {
        jmethodID get_name = env->GetMethodID(class_class, "getName", "()Ljava/lang/String;");
        if (get_name != nullptr) {
            auto text = static_cast<jstring>(env->CallObjectMethod(type, get_name));
            name = StringOf(env, text);
            if (text != nullptr) {
                env->DeleteLocalRef(text);
            }
        }
        env->DeleteLocalRef(class_class);
    }
    env->DeleteLocalRef(type);
    return name.empty() ? "?" : name;
}

// Dotted name of the class a jclass object represents, or empty.
std::string ClassObjectName(JNIEnv* env, jclass type) {
    if (type == nullptr) {
        return {};
    }
    std::string name;
    jclass class_class = env->GetObjectClass(type);
    if (class_class != nullptr) {
        jmethodID get_name = env->GetMethodID(class_class, "getName", "()Ljava/lang/String;");
        if (get_name != nullptr) {
            auto text = static_cast<jstring>(env->CallObjectMethod(type, get_name));
            name = StringOf(env, text);
            if (text != nullptr) {
                env->DeleteLocalRef(text);
            }
        }
        env->DeleteLocalRef(class_class);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    return name;
}

// Adds a class and all its supertypes to `names`.
void CollectTypeNames(JNIEnv* env, jclass type, std::set<std::string>& names, int depth) {
    if (type == nullptr || depth > 32) {
        return;
    }
    const std::string name = ClassObjectName(env, type);
    if (name.empty() || !names.insert(name).second) {
        return;
    }
    jclass class_class = env->GetObjectClass(type);
    if (class_class == nullptr) {
        env->ExceptionClear();
        return;
    }
    jmethodID get_super = env->GetMethodID(class_class, "getSuperclass", "()Ljava/lang/Class;");
    jmethodID get_interfaces =
        env->GetMethodID(class_class, "getInterfaces", "()[Ljava/lang/Class;");
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        get_super = nullptr;
        get_interfaces = nullptr;
    }
    if (get_super != nullptr) {
        jobject parent = env->CallObjectMethod(type, get_super);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        } else if (parent != nullptr) {
            CollectTypeNames(env, static_cast<jclass>(parent), names, depth + 1);
            env->DeleteLocalRef(parent);
        }
    }
    if (get_interfaces != nullptr) {
        auto interfaces =
            static_cast<jobjectArray>(env->CallObjectMethod(type, get_interfaces));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            interfaces = nullptr;
        }
        if (interfaces != nullptr) {
            const jsize count = env->GetArrayLength(interfaces);
            for (jsize i = 0; i < count; ++i) {
                jobject iface = env->GetObjectArrayElement(interfaces, i);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    break;
                }
                if (iface != nullptr) {
                    CollectTypeNames(env, static_cast<jclass>(iface), names, depth + 1);
                    env->DeleteLocalRef(iface);
                }
            }
            env->DeleteLocalRef(interfaces);
        }
    }
    env->DeleteLocalRef(class_class);
}

bool IsString(JNIEnv* env, jobject value) {
    // A global reference: a local one would die with the frame that made it, and
    // the tracer is called from every guest thread.
    static jclass string_class = [](JNIEnv* first) -> jclass {
        jclass found = first->FindClass("java/lang/String");
        if (found == nullptr) {
            first->ExceptionClear();
            return nullptr;
        }
        return static_cast<jclass>(first->NewGlobalRef(found));
    }(env);
    if (string_class == nullptr) {
        return false;
    }
    return env->IsInstanceOf(value, string_class) == JNI_TRUE;
}

// Array access is type-dispatched once, here, so the registrations below stay
// one line per entry point. The guest never sees a Java array: it gets a block
// of the HLE data area, and Release copies it back.
template <typename T>
void HostGetArrayRegion(JNIEnv* env, jarray array, jsize start, jsize length, T* buffer) {
    if constexpr (std::is_same_v<T, jboolean>) {
        env->GetBooleanArrayRegion(static_cast<jbooleanArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jbyte>) {
        env->GetByteArrayRegion(static_cast<jbyteArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jchar>) {
        env->GetCharArrayRegion(static_cast<jcharArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jshort>) {
        env->GetShortArrayRegion(static_cast<jshortArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jint>) {
        env->GetIntArrayRegion(static_cast<jintArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jlong>) {
        env->GetLongArrayRegion(static_cast<jlongArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jfloat>) {
        env->GetFloatArrayRegion(static_cast<jfloatArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jdouble>) {
        env->GetDoubleArrayRegion(static_cast<jdoubleArray>(array), start, length, buffer);
    }
}

template <typename T>
void HostSetArrayRegion(JNIEnv* env, jarray array, jsize start, jsize length, const T* buffer) {
    if constexpr (std::is_same_v<T, jboolean>) {
        env->SetBooleanArrayRegion(static_cast<jbooleanArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jbyte>) {
        env->SetByteArrayRegion(static_cast<jbyteArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jchar>) {
        env->SetCharArrayRegion(static_cast<jcharArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jshort>) {
        env->SetShortArrayRegion(static_cast<jshortArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jint>) {
        env->SetIntArrayRegion(static_cast<jintArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jlong>) {
        env->SetLongArrayRegion(static_cast<jlongArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jfloat>) {
        env->SetFloatArrayRegion(static_cast<jfloatArray>(array), start, length, buffer);
    } else if constexpr (std::is_same_v<T, jdouble>) {
        env->SetDoubleArrayRegion(static_cast<jdoubleArray>(array), start, length, buffer);
    }
}

template <typename T>
jarray HostNewArray(JNIEnv* env, jsize length) {
    if constexpr (std::is_same_v<T, jboolean>) {
        return env->NewBooleanArray(length);
    } else if constexpr (std::is_same_v<T, jbyte>) {
        return env->NewByteArray(length);
    } else if constexpr (std::is_same_v<T, jchar>) {
        return env->NewCharArray(length);
    } else if constexpr (std::is_same_v<T, jshort>) {
        return env->NewShortArray(length);
    } else if constexpr (std::is_same_v<T, jint>) {
        return env->NewIntArray(length);
    } else if constexpr (std::is_same_v<T, jlong>) {
        return env->NewLongArray(length);
    } else if constexpr (std::is_same_v<T, jfloat>) {
        return env->NewFloatArray(length);
    } else if constexpr (std::is_same_v<T, jdouble>) {
        return env->NewDoubleArray(length);
    }
}

// JNI function index inside struct JNINativeInterface, computed from the header
// so the table cannot drift from the ABI.
#define JNI_IDX(name) (offsetof(struct JNINativeInterface, name) / sizeof(void*))
#define JNI_VM_IDX(name) (offsetof(struct JNIInvokeInterface, name) / sizeof(void*))

// The calls the JNI spec allows while an exception is pending: the four that
// inspect it, and the deletes, releases, MonitorExit and frame calls that tidy
// up around it. FatalError stays out: the drop logs what the guest dies of.
constexpr bool CallableWithPendingException(std::size_t index) {
    switch (index) {
    case JNI_IDX(ExceptionOccurred):
    case JNI_IDX(ExceptionDescribe):
    case JNI_IDX(ExceptionClear):
    case JNI_IDX(ExceptionCheck):
    case JNI_IDX(PushLocalFrame):
    case JNI_IDX(PopLocalFrame):
    case JNI_IDX(DeleteLocalRef):
    case JNI_IDX(DeleteGlobalRef):
    case JNI_IDX(DeleteWeakGlobalRef):
    case JNI_IDX(MonitorExit):
    case JNI_IDX(ReleaseStringChars):
    case JNI_IDX(ReleaseStringUTFChars):
    case JNI_IDX(ReleaseStringCritical):
    case JNI_IDX(ReleaseBooleanArrayElements):
    case JNI_IDX(ReleaseByteArrayElements):
    case JNI_IDX(ReleaseCharArrayElements):
    case JNI_IDX(ReleaseShortArrayElements):
    case JNI_IDX(ReleaseIntArrayElements):
    case JNI_IDX(ReleaseLongArrayElements):
    case JNI_IDX(ReleaseFloatArrayElements):
    case JNI_IDX(ReleaseDoubleArrayElements):
    case JNI_IDX(ReleasePrimitiveArrayCritical):
        return true;
    default:
        return false;
    }
}

// The four that read or clear the pending exception itself.
constexpr bool InspectsPendingException(std::size_t index) {
    return index == JNI_IDX(ExceptionOccurred) || index == JNI_IDX(ExceptionDescribe) ||
           index == JNI_IDX(ExceptionClear) || index == JNI_IDX(ExceptionCheck);
}

// The entry points whose null answer is an ordinary Java value and not a
// failure. The indices are the dispatch table's own arithmetic, taken at the
// object-returning member of each family: Call<Object>Method and its two
// argument forms, the same for the nonvirtual and static families, an object
// field, a static object field, and an element of an object array. A map that
// had no previous value for a key, an accessor with nothing set yet and a
// token that has not been issued all answer null, and none of them is wrong.
constexpr bool NullIsAJavaValue(std::size_t index) {
    switch (index) {
    case 34:   // CallObjectMethod
    case 35:   // CallObjectMethodV
    case 36:   // CallObjectMethodA
    case 64:   // CallNonvirtualObjectMethod
    case 65:   // CallNonvirtualObjectMethodV
    case 66:   // CallNonvirtualObjectMethodA
    case 95:   // GetObjectField
    case 114:  // CallStaticObjectMethod
    case 115:  // CallStaticObjectMethodV
    case 116:  // CallStaticObjectMethodA
    case 145:  // GetStaticObjectField
    case 173:  // GetObjectArrayElement
        return true;
    default:
        return false;
    }
}

// Moves bytes between the arena and memory this process does not own, with the
// kernel making the copy, so a range whose owner has not mapped it answers
// EFAULT instead of killing us.
//
// A direct buffer's memory belongs to whoever made it, and MediaCodec maps an
// input buffer when it hands it over rather than when it lists it, so the
// address a ByteBuffer carries can be unreadable at the moment the guest asks
// for it and readable later, or the other way round after a flush or a
// release. Asking whether a range is mapped and copying after does not help:
// the owner works on its own thread, so the answer can go stale between the
// question and the copy. Only a copy the kernel checks as it makes it is safe.
// process_vm_readv is the one such call an application may use here, since
// /proc/self/mem is refused to an untrusted app.
//
// Both calls copy up to the first page they cannot reach and report that
// much, so a short answer means "this many bytes are good", not "nothing
// happened". It speaks only for the page it stopped at: the pages after that
// one may still be there, and a caller that needs to know has to ask them.
//
// EFAULT is the stop this design expects. The kernel answers it for any page
// it cannot pin: one that is not mapped, or not mapped for this direction, as
// a read-only page is for a write. Any other errno (ENOSYS where the calls are
// not built in, ENOMEM) means the copy did not happen for a reason that says
// nothing about the range, and a caller must not act on it as though the
// owner had let go.
struct ForeignCopy {
    std::size_t moved = 0;
    bool unreachable = false;  // stopped with EFAULT at byte `moved`
};

ForeignCopy CopyForeign(void* here, void* there, std::size_t length, bool from_there) {
    ForeignCopy result;
    if (length == 0) {
        return result;
    }
    static const pid_t self = ::getpid();
    while (result.moved < length) {
        ::iovec local{static_cast<std::byte*>(here) + result.moved, length - result.moved};
        ::iovec remote{static_cast<std::byte*>(there) + result.moved, length - result.moved};
        const ssize_t moved = from_there
                                  ? ::process_vm_readv(self, &local, 1, &remote, 1, 0)
                                  : ::process_vm_writev(self, &local, 1, &remote, 1, 0);
        if (moved > 0) {
            result.moved += static_cast<std::size_t>(moved);
            continue;
        }
        if (moved < 0 && errno == EINTR) {
            continue;
        }
        // Neither call answers 0 with bytes left to move; one that did would
        // say nothing about the range, and is read that way.
        const int failure = moved < 0 ? errno : 0;
        result.unreachable = failure == EFAULT;
        if (!result.unreachable && LogAllowed("jni-foreign-copy", 4)) {
            LogWrite(LogLevel::Error, "Armbat",
                     "jni: %s of %zu bytes stopped after %zu with errno %d, which says "
                     "nothing about whether the range is mapped",
                     from_there ? "read" : "write", length, result.moved, failure);
        }
        break;
    }
    return result;
}

// Bytes from `at` to the start of the next page.
std::size_t ToNextPage(const std::byte* at) {
    static const auto page = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    return static_cast<std::size_t>(page - reinterpret_cast<std::uintptr_t>(at) % page);
}

// Whether no page of a foreign range can be read. Each page is asked in turn,
// one byte apiece, since a copy that stops speaks only for the page it stopped
// at. A byte that arrives, or any failure but EFAULT, answers no. A call per
// page, so it is only asked once a copy has already stopped.
bool NothingReachable(std::byte* there, std::size_t length) {
    std::byte probe{};
    for (std::size_t at = 0; at < length; at += ToNextPage(there + at)) {
        if (!CopyForeign(&probe, there + at, 1, true).unreachable) {
            return false;
        }
    }
    return true;
}

std::string BinaryName(const std::string& descriptor) {
    std::string name = descriptor;
    if (!name.empty() && name[0] == 'L' && name.back() == ';') {
        name = name.substr(1, name.size() - 2);
    }
    // JNI FindClass takes "java/lang/String", loadClass takes
    // "java.lang.String". Arrays keep their descriptor form and are resolved by
    // Class.forName below.
    std::replace(name.begin(), name.end(), '/', '.');
    return name;
}

// `_0XXXX` names one UTF-16 code unit by its four hex digits. The name travels
// in modified UTF-8, so a unit below U+0080 is one byte, below U+0800 two and
// anything else three -- the encoding a surrogate half gets as well, which is
// how the name is stored in the class file.
bool DecodeUnitEscape(const std::string& text, std::size_t i, std::string* out,
                      std::size_t* used) {
    if (i + 6 > text.size() || text[i] != '_' || text[i + 1] != '0') {
        return false;
    }
    std::uint32_t unit = 0;
    for (std::size_t k = i + 2; k < i + 6; ++k) {
        const char c = text[k];
        unit <<= 4;
        if (c >= '0' && c <= '9') {
            unit |= static_cast<std::uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            unit |= static_cast<std::uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            unit |= static_cast<std::uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
    }
    if (unit == 0 || unit > 0xFFFFu) {
        return false;
    }
    if (unit < 0x80) {
        *out += static_cast<char>(unit);
    } else if (unit < 0x800) {
        *out += static_cast<char>(0xC0 | (unit >> 6));
        *out += static_cast<char>(0x80 | (unit & 0x3F));
    } else {
        *out += static_cast<char>(0xE0 | (unit >> 12));
        *out += static_cast<char>(0x80 | ((unit >> 6) & 0x3F));
        *out += static_cast<char>(0x80 | (unit & 0x3F));
    }
    *used = 6;
    return true;
}

std::string DecodeMangled(const std::string& text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '_') {
            out += text[i];
            continue;
        }
        std::size_t used = 0;
        if (DecodeUnitEscape(text, i, &out, &used)) {
            i += used - 1;   // the loop's ++i lands past the escape
            continue;
        }
        if (i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == '1') {
                out += '_';
                i += 1;
                continue;
            }
            if (next == '2') {
                out += ';';
                i += 1;
                continue;
            }
            if (next == '3') {
                out += '[';
                i += 1;
                continue;
            }
        }
        out += '/';
    }
    return out;
}

// Splits a Java_* symbol into its package segments, the method name and, when the
// method is overloaded, the mangled signature. `_1`, `_2` and `_3` are escapes,
// a plain `_` separates names and `__` introduces the signature.
bool SplitJavaSymbol(const std::string& symbol, std::vector<std::string>* segments,
                     std::string* signature) {
    if (symbol.rfind("Java_", 0) != 0) {
        return false;
    }
    std::string current;
    std::size_t i = 5;
    while (i < symbol.size()) {
        const char c = symbol[i];
        if (c != '_') {
            current += c;
            ++i;
            continue;
        }
        if (i + 1 < symbol.size()) {
            std::size_t used = 0;
            if (DecodeUnitEscape(symbol, i, &current, &used)) {
                i += used;
                continue;
            }
            const char next = symbol[i + 1];
            if (next == '1') {
                current += '_';
                i += 2;
                continue;
            }
            if (next == '2') {
                current += ';';
                i += 2;
                continue;
            }
            if (next == '3') {
                current += '[';
                i += 2;
                continue;
            }
            if (next == '_') {
                // Overloaded method: the rest is the mangled signature.
                if (!current.empty()) {
                    segments->push_back(current);
                }
                *signature = DecodeMangled(symbol.substr(i + 2));
                return !segments->empty();
            }
        }
        if (!current.empty()) {
            segments->push_back(current);
        }
        current.clear();
        ++i;
    }
    if (!current.empty()) {
        segments->push_back(current);
    }
    return segments->size() >= 2;
}

}  // namespace

void UseHostVm(JNIEnv* env) {
    if (g_vm == nullptr && env != nullptr) {
        env->GetJavaVM(&g_vm);
    }
}

void DetachHostThread() {
    if (g_vm == nullptr) {
        return;
    }
    JNIEnv* env = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        return;
    }
    // A reference the bridge made is a global one, which the runtime does not
    // touch when the thread goes: the guest's thread-local references have to be
    // dropped here, at the point where the platform would have dropped them.
    if (JniBridge* bridge = CurrentJniBridge()) {
        bridge->ReleaseThreadReferences();
    }
    g_vm->DetachCurrentThread();
}

struct JniBridge::Impl {
    explicit Impl(GuestContainer& world)
        : container(world),
          machine(world.Machine()),
          arena(world.Arena()),
          imports(world.Imports()) {}

    struct NativeMethod {
        std::uint32_t entry = 0;
        std::string signature;
        std::string name;
        // Whether this container answers the method instead of running it: -1
        // until the first call decides (see AnswersInstead). The answer is
        // derived from immutable data -- the configured list and the module
        // table -- so two threads arriving at once compute the same byte.
        std::int8_t answered = -1;
    };

    struct MethodRef {
        MethodRef(jmethodID method_value, const std::string& method_name,
                  const std::string& method_signature, bool method_static,
                  jclass method_owner)
            : method(method_value),
              name(method_name),
              signature(method_signature),
              is_static(method_static),
              owner(method_owner) {}

        jmethodID method = nullptr;
        std::string name;
        std::string signature;
        bool is_static = false;
        // Set when a platform method is redirected to a container implementation.
        std::atomic<jclass> owner;
    };

    struct FieldRef {
        jfieldID field = nullptr;
        std::string signature;
        bool is_static = false;
    };

    // The bridge whose trampolines are executing. There is one guest world per
    // process, so one instance.
    static Impl* current;

    GuestContainer& container;
    A32Machine& machine;
    GuestArena& arena;
    HleRegistry& imports;

    // Java keeps an array outside the arena, so Get<Type>ArrayElements hands the
    // guest a block of its own. A guest that holds that pointer and reads it again
    // later expects to watch the array: on the platform the pointer is the array's
    // own storage, and a Java method it calls in between (a Canvas rasteriser is
    // the case that led here) writes the new contents straight into it. Copying
    // only on the Get leaves such a guest with the snapshot it took -- an empty
    // text surface forever -- so the live blocks are refreshed after each call.
    struct ElementsAlias {
        jobject array = nullptr;
        std::uint32_t block = 0;
        jsize length = 0;
        std::uint64_t bytes = 0;
        void (*refresh)(JNIEnv*, jobject, jsize, void*) = nullptr;
        // Owned by the thread that acquired it; another thread refreshing this block
        // would overwrite audio samples while the owner is still filling them.
        std::uintptr_t owner = 0;
    };
    // A guest that holds a block for the whole session is the point of this; a
    // guest that leaks one per frame is not worth an unbounded table.
    static constexpr std::size_t kAliasCount = 8;
    // One pass is bounded, so a guest sitting on several megabytes of Java arrays
    // does not pay for all of them on every call it makes.
    static constexpr std::uint64_t kAliasBudget = 16u << 20;
    std::mutex alias_mutex;
    std::vector<ElementsAlias> aliases;
    std::atomic<std::size_t> alias_count{0};

    // Guest references. Index 0 is null, so a handle is 1-based. A slot whose
    // object is null is free and can be reused; a global entry belongs to the
    // guest until it calls DeleteGlobalRef.
    struct Ref {
        jobject object = nullptr;
        bool guest_owned = false;
        std::uint32_t generation = 0;
        bool deleted = false;
        // Set when the guest resolves the handle, cleared by every budget pass.
        // A reference the guest keeps using survives; one it made and left
        // behind is dropped on the second pass.
        mutable bool touched = false;
        // The reference belongs to a native call's frame, so that frame releases
        // it when the call returns. The budget never touches these: dropping one
        // early is what turns a handle the guest still holds into a null.
        bool frame_owned = false;
        // Shallow Java size this reference keeps alive, when it is known. Arrays
        // are the ones that matter: a decoded image is a quarter of a megabyte.
        std::uint32_t bytes = 0;
        // Guest address of a Dalvik-shaped copy of this array: 8-byte header,
        // length at +8, elements at +16. Native code written for Dalvik reads a
        // jbyte[] through those offsets instead of calling JNI, so an array the
        // guest gets as a small integer handle faults on the first element.
        std::uint32_t mirror = 0;
        std::uint32_t mirror_length = 0;
        // Element descriptor of the copy ('B', 'I', ...), 0 when there is none.
        char mirror_kind = 0;
        // Set when the guest was handed the copy since Java last saw it. A
        // clean copy can be refreshed from Java; a dirty one is the newer side
        // and must reach Java before it is overwritten.
        bool mirror_dirty = false;
    };
    std::vector<Ref> refs;
    std::vector<std::uint32_t> free_refs;
    std::uint32_t next_generation = 0;
    std::unordered_map<jobject, std::uint32_t> ref_ids;
    // Handles the guest keeps for the life of the process: the activity object
    // and the classes it caches. Looked up by identity, not by pointer -- see
    // PersistentHandle.
    std::vector<std::pair<jobject, std::uint32_t>> persistent_refs;
    // The value of an object handed to the guest is visible to it, and a guest
    // is entitled to read it as the identity of that object: Bio4's input panel
    // keeps the pointer id of ACTION_DOWN and ignores ACTION_UP while it
    // differs. A device answers the same value on both calls because its
    // local-reference table reuses the slot; this table mints a new index every
    // time, so the gesture falls apart into one id per message. The last few
    // objects that arrived as call arguments are remembered by identity, and
    // the slot they had is given back to them while it is still free.
    struct RecentArg {
        jobject object = nullptr;  // our own reference: the table entry dies with the call
        std::uint32_t handle = 0;
    };
    static constexpr std::size_t kRecentArgs = 16;
    std::vector<RecentArg> recent_args;  // guarded by refs_mutex
    // Guest copies are addresses, and reference indices are small, so every
    // handle at or above this value is a mirror address rather than a slot.
    static constexpr std::uint32_t kMirrorBase = 0x01000000;
    std::unordered_map<std::uint32_t, std::uint32_t> mirror_slots;

    // Local references the guest has handed out and not deleted. The platform
    // frees them when the native call that made them returns; the container
    // cannot see every such point -- a native activity's own event loop makes
    // JNI calls without ever entering Java -- and code that counts on the frame
    // (Unity builds two arrays per touch event and deletes only the class
    // references) would otherwise fill ART's global table and abort the process.
    // The budget gives those references the lifetime the platform gives them:
    // when too many are alive, the ones the guest has stopped resolving go,
    // and a cache it keeps using survives.
    static constexpr std::size_t kLocalRefBudget = 16384;
    // References made in the last few calls are never dropped: a routine creates
    // an argument array and uses it two calls later, and the budget runs before
    // that use.
    static constexpr std::size_t kLocalRefRecent = 4096;
    // The same budget in bytes. One reference can name a 256 KiB pixel array --
    // an image loader that decodes through Java hands one out per file and then
    // never deletes it -- so the count budget alone would let a few hundred
    // files pin the whole Java heap. Arrays below kTrackedArrayBytes are left to
    // the count budget; they cannot starve the heap at that size.
    static constexpr std::size_t kLocalRefBytes = 48u * 1024u * 1024u;
    static constexpr std::size_t kTrackedArrayBytes = 4096;
    // A pass runs before every call while the table is over budget, so the
    // overshoot is one pass. Arrays are created and consumed within a few calls,
    // hence the much smaller window when the byte budget is what blew.
    static constexpr std::size_t kLocalRefRecentLarge = 256;
    std::vector<std::uint32_t> local_refs;   // guarded by refs_mutex
    std::vector<std::uint32_t> dropped_refs_;   // guarded by refs_mutex
    std::atomic<std::size_t> local_ref_count{0};
    std::atomic<std::size_t> local_ref_history{0};
    std::atomic<std::size_t> local_ref_bytes{0};
    // What the last budget pass left behind: the walk only runs again once the
    // table grew past it. Guarded by refs_mutex.
    std::size_t trim_live_watermark = 0;
    std::size_t trim_bytes_watermark = 0;
    // A registered method or field is published one entry at a time through an
    // atomic slot. A caller reads the signature it marshals arguments by while
    // another thread may be registering the next method, so the entries may
    // neither move nor be read half-written.
    static constexpr std::size_t kMaxMethods = 16384;
    static constexpr std::size_t kMaxFields = 4096;
    std::unique_ptr<std::atomic<MethodRef*>[]> method_slots;
    std::unique_ptr<std::atomic<FieldRef*>[]> field_slots;
    std::atomic<std::uint32_t> method_count{0};
    std::atomic<std::uint32_t> field_count{0};
    // Real JNI answers the same jmethodID for the same method for the life of the
    // VM. Callers key their own caches by it (Unity's proxy bridge does), so a
    // fresh index per call turns a cached method into an unknown one.
    std::unordered_map<jmethodID, std::uint32_t> method_ids;
    // Same contract for fields: a lookup repeated on every touch event must not
    // mint a new slot, or the table fills and its ids turn into zero. A jfieldID
    // is only unique within its class: on Android 17 an int and an object field
    // of two classes share one, so the type is part of the key.
    std::map<std::tuple<jfieldID, std::string, bool>, std::uint32_t> field_ids;

    jobject loader = nullptr;
    jmethodID loader_load_class = nullptr;

    std::vector<std::function<void(HleCall&)>> jni_calls;
    std::vector<std::function<void(HleCall&)>> vm_calls;
    // Guest threads reach these at the same time, and a vector<bool> packs eight
    // flags into one word: even writes to different indexes would race there.
    std::unique_ptr<std::atomic_bool[]> warned;
    std::unique_ptr<std::atomic_bool[]> seen;
    int main_calls = 0;

    std::uint32_t env_pointer = 0;
    std::uint32_t vm_pointer = 0;

    std::uint8_t* trampolines = nullptr;
    std::size_t trampolines_used = 0;
    // Appended to while the guest runs: libunity registers more natives the
    // second time JNI_OnLoad runs, and another thread may be calling a method
    // registered earlier at that moment. The storage is reserved for the whole
    // pool up front, so an append never moves an entry a caller is reading, and
    // the count is published after the entry is complete: a reader only ever
    // indexes a slot the writer has finished. A deque would keep element
    // addresses stable but not its own block map, which a concurrent read also
    // walks.
    std::vector<NativeMethod> natives;
    std::atomic<std::uint32_t> natives_published{0};

    // Libraries and Java calls answered instead of run; each flag is false
    // unless the archive's silence entries use that list.
    std::vector<std::string> silenced_libraries;
    std::vector<std::string> silenced_calls;
    std::atomic<bool> silencing{false};
    std::atomic<bool> answering_calls{false};

    // A direct buffer Java allocated lives in host memory that only the JVM can
    // address, while the guest can address nothing but the arena. The guest
    // therefore gets an arena copy of it, refreshed when it asks for the
    // address and written back once control passes to Java. The key is the host
    // address: it names the memory itself, so a buffer the collector frees and a
    // later one reuses the same block still maps to the right contents.
    struct DirectMirror {
        // The Java buffer, kept alive for as long as the guest can still reach
        // this copy: without the reference the collector may free the memory the
        // flush writes into.
        jobject ref = nullptr;
        std::byte* host = nullptr;
        std::uint32_t guest = 0;
        std::uint64_t capacity = 0;
        // Guest block size; stays fixed when a smaller buffer reuses it.
        std::uint64_t block = 0;
        // Handed to the guest and not yet fully written back. Only these are
        // written back.
        // A mirror the guest did not ask for holds whatever Java had when it was
        // last read, and Java refills a buffer between two native calls: writing
        // that copy back would restore bytes Java has already replaced.
        //
        // A guest that caches the address and writes into it without asking
        // again is the one case this cannot see; the next refresh then replaces
        // its bytes with Java's. Native code that fills a buffer for Java asks
        // for the address on the call that fills it, which is the path this
        // keeps fast: the copy happens once per boundary, not once per buffer.
        bool handed_out = false;
        // Which thread is in the middle of a guest call that was handed this
        // buffer. A boundary in another thread must not write the copy back
        // while this one is still filling it: the two calls run side by side,
        // and the audio thread's block was being replaced by the previous one
        // whenever the render thread reached a boundary first.
        std::uintptr_t owner = 0;
        // How much of this hand-out the write back has settled, from the
        // start. One that stops short resumes here rather than from zero, as
        // Java may since have changed the part it already has; that part is
        // Java's again, so a refresh may copy it in. Zero whenever the mirror
        // is not handed out.
        std::uint64_t written = 0;
    };
    // The part of a mirror whose newest bytes are Java's: all of it, unless the
    // guest was handed it, and then only what the write back has settled. A
    // refresh copies this much and no more, so it never lands on bytes the
    // guest wrote that have not been delivered.
    static std::size_t JavaOwned(const DirectMirror& mirror) {
        return static_cast<std::size_t>(mirror.handed_out ? mirror.written : mirror.capacity);
    }
    // Identity of the calling thread for the mirror table. A buffer is mirrored
    // per thread, so two threads filling the same Java buffer do not write into
    // each other's copy.
    static std::uintptr_t MirrorThread() {
        static thread_local const char token = 0;
        return reinterpret_cast<std::uintptr_t>(&token);
    }
    // Handed out by this thread and not yet written back.
    static inline thread_local std::size_t mirror_pending = 0;
    // Set once this thread creates or adopts a mirror; stale true only costs a scan.
    static inline thread_local bool mirror_owned = false;
    std::vector<DirectMirror> mirrors;
    ARMBAT_LOCKABLE(std::mutex, mirrors_mutex);
    // Buffers are pinned, so every one of them holds its memory until the world
    // ends: the table is capped rather than grown without limit. A guest that
    // asks for more distinct buffers than this is doing something the mirror
    // cannot serve, and the log says so once.
    static constexpr std::size_t kMirrorLimit = 256;
    // Read without the lock on every JNI call: the answer to "is there anything
    // to write back" is no nearly always, and a lock there would sit on the path
    // every guest JNI call takes.
    std::atomic<std::size_t> mirror_count{0};
    bool mirror_refused = false;
    // Direct-mirror blocks are pinned for the run, so they live outside the
    // guest heap in a lazy-mapped range guests never map themselves.
    static constexpr std::uint64_t kMirrorBlockAlign = 0x10000u;
    std::uint32_t mirror_next = GuestArena::kMirrorBase;  // guarded by mirrors_mutex

    // Re-entrant on one thread. RegisterExports binds Java_* symbols by asking
    // the guest loader for their classes, and Class.forName runs static
    // initializers: an app whose initializer calls System.loadLibrary comes back
    // into the bridge from the same thread, through libraryLoaded and the
    // library's own JNIEnv->RegisterNatives. A plain mutex parks that thread on
    // itself, which is what a Marmalade title did at its first class initializer.
    ARMBAT_LOCKABLE(std::recursive_mutex, mutex);

    // Guest threads call JNI concurrently: the reference tables are shared, and
    // an unsynchronized push_back here reallocates host memory under another
    // thread's feet (that is how a guest pointer ended up inside the loader).
    mutable ARMBAT_LOCKABLE(std::recursive_mutex, refs_mutex);

    // java.io.File, resolved once. A guest path entering a File is the one
    // place where the Java half and the native half of an application have to
    // agree on which file they mean.
    jclass file_class = nullptr;

    // ---- references -------------------------------------------------------

    // Called from an env stub; diagnostics name the stub that produced a null.
    // Guest threads call JNI at the same time, so these are per-thread: a shared
    // string names a null after whichever call happened to run last elsewhere,
    // which is worse than no name at all.
    inline static thread_local std::size_t current_env_index = 0;
    inline static thread_local std::uint32_t current_env_lr = 0;
    inline static thread_local const MethodRef* current_call = nullptr;

    // Takes a pending throwable off the thread so the bridge can make JNI calls
    // of its own for a call the spec allows with one pending. Null if none.
    static jthrowable SetAsidePendingException(JNIEnv* env) {
        if (!env->ExceptionCheck()) {
            return nullptr;
        }
        jthrowable thrown = env->ExceptionOccurred();
        env->ExceptionClear();
        return thrown;
    }

    // Makes it pending again, unless the call raised one of its own.
    static void RestorePendingException(JNIEnv* env, jthrowable thrown) {
        if (!env->ExceptionCheck()) {
            env->Throw(thrown);
        }
        env->DeleteLocalRef(thrown);
    }

    // Guest native code cannot handle a Java exception: there is no catch block
    // in C, and code of the archive's era almost never checks for one. Left
    // pending, the throwable follows the guest into its next JNI call, where
    // CheckJNI ends the whole process -- and that next call could not have done
    // anything useful with an exception pending anyway. The framework's refusal
    // is therefore logged and dropped, and the call that follows answers what
    // the platform of that era answered: null. The calls the JNI spec allows
    // with an exception pending are exempt (CallableWithPendingException), so a
    // guest that tidies up or looks first still sees it.
    //
    // `context` names where the throwable was found: a guest env call, or the
    // return to the Java half of this process, which is the same trap seen from
    // the other side.
    static void DropPendingException(JNIEnv* env, const char* context) {
        if (!env->ExceptionCheck()) {
            return;
        }
        jthrowable thrown = env->ExceptionOccurred();
        env->ExceptionClear();
        if (thrown == nullptr) {
            return;
        }
        // With the throwable no longer pending, the calls below are ordinary
        // JNI. `getName` is a method of Class, not of the throwable, and asking
        // for it on the throwable itself raises a NoSuchMethodError that would
        // replace the exception this log line is about.
        std::string type_name = "?";
        std::string message;
        jclass type = env->GetObjectClass(thrown);
        if (type != nullptr) {
            jclass class_class = env->GetObjectClass(type);
            if (class_class != nullptr) {
                jmethodID get_name =
                    env->GetMethodID(class_class, "getName", "()Ljava/lang/String;");
                if (get_name != nullptr) {
                    auto text = static_cast<jstring>(env->CallObjectMethod(type, get_name));
                    type_name = StringOf(env, text);
                    if (text != nullptr) {
                        env->DeleteLocalRef(text);
                    }
                }
                env->DeleteLocalRef(class_class);
            }
            jmethodID get_message = env->GetMethodID(type, "getMessage", "()Ljava/lang/String;");
            if (get_message != nullptr) {
                auto text = static_cast<jstring>(env->CallObjectMethod(thrown, get_message));
                message = StringOf(env, text);
                if (text != nullptr) {
                    env->DeleteLocalRef(text);
                }
            }
            env->DeleteLocalRef(type);
        }
        if (LogAllowed("jni-pending", 16)) {
            ARMBAT_LOG_WARN("Armbat",
                                "jni: dropped %s%s%s from the guest's native side %s",
                                type_name.c_str(), message.empty() ? "" : ": ", message.c_str(),
                                context);
        }
        env->DeleteLocalRef(thrown);
    }

    // Shallow size of an array the guest is being handed. Only arrays big enough
    // to matter for the byte budget are counted; a decoded 256x256 image is
    // exactly the case that fills the heap (int[65538] is 256 KiB plus header).
    static std::size_t ArrayBytesOf(JNIEnv* env, jobject object, const char* descriptor) {
        if (object == nullptr || descriptor == nullptr || descriptor[0] != '[' ||
            env->ExceptionCheck()) {
            return 0;
        }
        std::size_t width = sizeof(void*);
        switch (descriptor[1]) {
            case 'Z':
            case 'B': width = 1; break;
            case 'C':
            case 'S': width = 2; break;
            case 'I':
            case 'F': width = 4; break;
            case 'J':
            case 'D': width = 8; break;
            default: break;
        }
        const jsize length = env->GetArrayLength(static_cast<jarray>(object));
        const std::size_t elements = static_cast<std::size_t>(length) * width;
        return elements >= kTrackedArrayBytes ? elements + 16 : 0;
    }

    // ART answers a call that returns an object with a *local* reference: an
    // entry in the calling thread's local table, released when a native call
    // returns to Java. A guest thread that runs its own loop never returns to
    // Java, so that entry stays forever -- and it is not the handle the guest
    // uses anyway, the global reference made below is. A heap dump of a guest
    // that decodes images through Java showed 921 image arrays (229 MB) sitting
    // in one thread's local table while the handles accounted for 32 MB.
    static void ReleaseIfLocal(JNIEnv* env, jobject object) {
        if (object != nullptr && env->GetObjectRefType(object) == JNILocalRefType) {
            env->DeleteLocalRef(object);
        }
    }

    // Hands a freshly inserted local handle its lifetime: the native call's
    // frame when there is one, the thread's exit list otherwise. Only a handle
    // that no frame owns can ever be retired by the budget.
    //
    // Caller holds refs_mutex.
    void TrackLocal(std::uint32_t handle) {
        const bool framed = !g_local_frames.empty();
        if (framed) {
            g_local_frames.back().push_back(
                PendingRef{handle, refs[handle - 1].generation, false});
        } else {
            // Nothing else will hand it back: the guest runs its own loop and
            // never returns to Java, so only the thread's exit can release it.
            g_thread_refs.push_back(handle);
        }
        refs[handle - 1].frame_owned = framed;
        local_refs.push_back(handle);
        local_ref_count.fetch_add(1, std::memory_order_relaxed);
        local_ref_history.store(local_refs.size(), std::memory_order_relaxed);
    }

    // `own_local` says whether the caller obtained `object` from a JNI call it
    // made (and so may delete the local reference ART made for it). A reference
    // ART passes into a native method belongs to the Java frame and is left
    // alone.
    // `array_kind` is the element descriptor when the caller knows from the
    // signature that the object is a one-dimensional primitive array. Such an
    // array gets a guest copy and the guest sees its address, because native
    // code built against Dalvik reads the payload at +16 instead of calling
    // Get<Type>ArrayElements.
    // `intern` says the value is handed to the guest as an argument of a Java
    // call, where the guest may compare it with the value it got for the same
    // object last time (see RecentArg).
    std::uint32_t Handle(JNIEnv* env, jobject object, std::size_t bytes = 0,
                         bool own_local = true, char array_kind = 0, bool intern = false) {
        if (env->ExceptionCheck()) {
            // CheckJNI kills the process when a global ref is made with a pending
            // exception; a device running the same app non-debuggable would just
            // keep it pending. Hand the exception back to the guest and answer
            // with a null handle.
            jthrowable thrown = env->ExceptionOccurred();
            env->ExceptionClear();
            if (thrown != nullptr) {
                env->Throw(thrown);
                env->DeleteLocalRef(thrown);
            }
            return 0;
        }
        if (object == nullptr) {
            // A failed lookup is an Error; a null that is a legal Java answer goes
            // to Debug. Each has its own sample budget, so frequent legal nulls
            // cannot crowd out errors. ExceptionOccurred's null means "no exception".
            if (current_env_index != 0 && current_env_index != JNI_IDX(ExceptionOccurred)) {
                const bool legal = NullIsAJavaValue(current_env_index);
                if (LogAllowed(legal ? "jni-null-value" : "jni-null", 40)) {
                    LogWrite(legal ? LogLevel::Debug : LogLevel::Error, "Armbat",
                             "jni: #%zu at 0x%08x produced a null object%s%s%s",
                             current_env_index, current_env_lr,
                             current_call != nullptr ? " from " : "",
                             current_call != nullptr ? current_call->name.c_str() : "",
                             current_call != nullptr ? current_call->signature.c_str() : "");
                }
            }
            return 0;
        }
        const std::lock_guard lock(refs_mutex);
        const auto known = ref_ids.find(object);
        if (known != ref_ids.end()) {
            // ART answers a different reference for the same object on different
            // calls, and a reference slot can name another object once the frame
            // that owned it pops, so a key is verified and not trusted.
            if (env->IsSameObject(refs[known->second - 1].object, object)) {
                // The handle exists; the local reference ART just made is still
                // ours to drop.
                if (own_local) {
                    ReleaseIfLocal(env, object);
                }
                if (array_kind != 0) {
                    EnsureArrayMirrorLocked(env, known->second, array_kind);
                }
                return VisibleLocked(known->second);
            }
            ref_ids.erase(known);
        }
        // Every handle is a real global reference. The guest hands handles to
        // other threads and gives them back to Java after the call that made
        // them (Unity's proxy return does exactly that); a local reference is
        // dead in both cases.
        const std::uint32_t reclaimed = intern ? ReclaimArgLocked(env, object) : 0;
        jobject kept = env->NewGlobalRef(object);
        if (kept == nullptr) {
            ARMBAT_LOG_ERROR("Armbat",
                                "jni: #%zu could not make a ref of %p (refs=%zu)",
                                current_env_index, static_cast<void*>(object), refs.size());
            return 0;
        }
        std::uint32_t handle = reclaimed;
        if (handle != 0) {
            // The same object taking back the slot it had: the guest compares
            // these values and would see a different object otherwise.
            ++next_generation;
            refs[handle - 1] = Ref{kept, false, next_generation, false};
        } else {
            handle = InsertRef(kept, false);
        }
        ref_ids.emplace(kept, handle);
        if (bytes != 0) {
            const std::uint32_t tracked =
                static_cast<std::uint32_t>(bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : bytes);
            refs[handle - 1].bytes = tracked;
            local_ref_bytes.fetch_add(tracked, std::memory_order_relaxed);
        }
        if (array_kind != 0) {
            EnsureArrayMirrorLocked(env, handle, array_kind);
        }
        TrackLocal(handle);
        if (intern) {
            RememberArgLocked(env, object, handle);
        }
        if (own_local) {
            ReleaseIfLocal(env, object);
        }
        return VisibleLocked(handle);
    }

    // Caller holds refs_mutex. Answers the slot this object had the last time a
    // Java call handed it to the guest, and only while that slot is free: a
    // live slot belongs to another object and is never taken from it.
    std::uint32_t ReclaimArgLocked(JNIEnv* env, jobject object) {
        for (const RecentArg& recent : recent_args) {
            if (recent.handle > refs.size() || refs[recent.handle - 1].object != nullptr) {
                continue;
            }
            if (env->IsSameObject(recent.object, object)) {
                return recent.handle;
            }
        }
        return 0;
    }

    // Caller holds refs_mutex. The ring owns its own reference because the
    // table entry for the handle dies with the call, and the next call needs
    // the object to compare against.
    void RememberArgLocked(JNIEnv* env, jobject object, std::uint32_t handle) {
        for (std::size_t i = 0; i < recent_args.size(); ++i) {
            if (recent_args[i].handle != handle) {
                continue;
            }
            env->DeleteGlobalRef(recent_args[i].object);
            recent_args.erase(recent_args.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
        jobject held = env->NewGlobalRef(object);
        if (held == nullptr) {
            return;
        }
        recent_args.insert(recent_args.begin(), RecentArg{held, handle});
        while (recent_args.size() > kRecentArgs) {
            env->DeleteGlobalRef(recent_args.back().object);
            recent_args.pop_back();
        }
    }

    // A handle the guest keeps for the life of the process. The reference is
    // made in the caller's frame but never released by it: the platform hands
    // an activity object to native code once and the archive uses it from every
    // thread afterwards.
    //
    // The cache is searched by identity, not by pointer. Every Java call hands
    // the same object a fresh local reference, so keying on the pointer made a
    // new global reference on every frame: Monster Hunter reached ART's 51200
    // global reference limit in five minutes and aborted. The list holds the
    // activity and the classes it caches -- hundreds of entries at most, so a
    // linear scan is cheaper than a hash of pointers that never repeat.
    std::uint32_t PersistentHandle(JNIEnv* env, jobject object) {
        if (object == nullptr) {
            return 0;
        }
        const std::lock_guard lock(refs_mutex);
        for (const auto& [known, handle] : persistent_refs) {
            if (env->IsSameObject(known, object)) {
                return VisibleLocked(handle);
            }
        }
        jobject kept = env->NewGlobalRef(object);
        if (kept == nullptr) {
            return 0;
        }
        const std::uint32_t handle = InsertRef(kept, true);
        persistent_refs.emplace_back(kept, handle);
        return handle;
    }

    // Caller holds refs_mutex.
    std::uint32_t InsertRef(jobject object, bool guest_owned) {
        ++next_generation;
        if (!free_refs.empty()) {
            const std::uint32_t handle = free_refs.back();
            free_refs.pop_back();
            refs[handle - 1] = Ref{object, guest_owned, next_generation, false};
            return handle;
        }
        refs.push_back(Ref{object, guest_owned, next_generation, false});
        return static_cast<std::uint32_t>(refs.size());
    }

    // Width of one element of a primitive array kind, or 0 when the kind is not
    // a primitive array. `kind` is a JNI descriptor character.
    static std::size_t ElementWidth(char kind) {
        switch (kind) {
            case 'Z':
            case 'B':
                return 1;
            case 'C':
            case 'S':
                return 2;
            case 'I':
            case 'F':
                return 4;
            case 'J':
            case 'D':
                return 8;
            default:
                return 0;
        }
    }

    // JNI descriptor character of the primitive array element type C++ uses.
    template <typename T>
    static constexpr char ElementKindOf() {
        if constexpr (std::is_same_v<T, jboolean>) {
            return 'Z';
        } else if constexpr (std::is_same_v<T, jbyte>) {
            return 'B';
        } else if constexpr (std::is_same_v<T, jchar>) {
            return 'C';
        } else if constexpr (std::is_same_v<T, jshort>) {
            return 'S';
        } else if constexpr (std::is_same_v<T, jint>) {
            return 'I';
        } else if constexpr (std::is_same_v<T, jlong>) {
            return 'J';
        } else if constexpr (std::is_same_v<T, jfloat>) {
            return 'F';
        } else {
            return 'D';
        }
    }

    // The element kind of a one-dimensional primitive array signature ("[B",
    // "[I", ...), or 0 when the signature names anything else. Object and
    // multi-dimensional arrays stay plain handles: their elements are
    // references, and a guest-side copy could not keep them meaningful.
    static char ArrayElementKind(const char* descriptor) {
        if (descriptor == nullptr || descriptor[0] != '[') {
            return 0;
        }
        return ElementWidth(descriptor[1]) != 0 ? descriptor[1] : 0;
    }

    template <typename T>
    static void CopyElements(JNIEnv* env, jobject array, void* data, std::size_t length,
                             bool to_guest) {
        const auto start = static_cast<jsize>(0);
        const auto count = static_cast<jsize>(length);
        if (to_guest) {
            HostGetArrayRegion<T>(env, static_cast<jarray>(array), start, count,
                                  static_cast<T*>(data));
        } else {
            HostSetArrayRegion<T>(env, static_cast<jarray>(array), start, count,
                                  static_cast<const T*>(data));
        }
    }

    // Moves a mirrored array between Java and its guest copy. Reading the Java
    // object fills the copy; writing it back is what makes a guest routine that
    // filled the array visible to Java.
    void CopyArrayData(JNIEnv* env, jobject array, char kind, std::uint32_t guest,
                       std::uint32_t length, bool to_guest) {
        void* data = arena.Ptr(guest + 16);
        switch (kind) {
            case 'Z':
                CopyElements<jboolean>(env, array, data, length, to_guest);
                break;
            case 'B':
                CopyElements<jbyte>(env, array, data, length, to_guest);
                break;
            case 'C':
                CopyElements<jchar>(env, array, data, length, to_guest);
                break;
            case 'S':
                CopyElements<jshort>(env, array, data, length, to_guest);
                break;
            case 'I':
                CopyElements<jint>(env, array, data, length, to_guest);
                break;
            case 'J':
                CopyElements<jlong>(env, array, data, length, to_guest);
                break;
            case 'F':
                CopyElements<jfloat>(env, array, data, length, to_guest);
                break;
            case 'D':
                CopyElements<jdouble>(env, array, data, length, to_guest);
                break;
            default:
                break;
        }
    }

    // The reference slot a guest handle names. An ordinary handle is the slot
    // itself; anything at or above kMirrorBase is a copy address and is looked
    // up in its own table.
    bool IndexLocked(std::uint32_t handle, std::uint32_t* index) const {
        if (handle >= kMirrorBase) {
            const auto found = mirror_slots.find(handle);
            if (found == mirror_slots.end()) {
                return false;
            }
            const std::uint32_t slot = found->second;
            // The heap hands a freed block to the next copy, so an address that
            // outlived its reference would otherwise name its successor.
            if (slot == 0 || slot > refs.size() || refs[slot - 1].mirror != handle) {
                return false;
            }
            *index = slot;
            return true;
        }
        if (handle == 0 || handle > refs.size()) {
            return false;
        }
        *index = handle;
        return true;
    }

    // What the guest knows a reference by: the copy address for a mirrored
    // array, the slot for everything else.
    std::uint32_t VisibleLocked(std::uint32_t index) const {
        const Ref& entry = refs[index - 1];
        return entry.mirror != 0 ? entry.mirror : index;
    }

    // Caller holds refs_mutex. Builds the guest copy of an array. Dalvik's
    // ArrayObject is an 8-byte object header, the length at +8 and the payload
    // at +16, and native code built for it reads a jbyte[] through exactly
    // those offsets instead of asking JNI for the contents.
    bool CreateMirrorLocked(JNIEnv* env, std::uint32_t index, char kind) {
        const std::size_t width = ElementWidth(kind);
        Ref& entry = refs[index - 1];
        if (width == 0 || entry.object == nullptr || entry.mirror != 0) {
            return false;
        }
        const jsize length = env->GetArrayLength(static_cast<jarray>(entry.object));
        if (length < 0) {
            return false;
        }
        const std::uint64_t bytes = 16u + static_cast<std::uint64_t>(length) * width;
        if (bytes > 0x3FFFFFFFu) {
            return false;
        }
        const std::uint32_t guest = container.Heap().Allocate(static_cast<std::uint32_t>(bytes));
        if (guest == 0) {
            if (LogAllowed("jni-mirror-room", 4)) {
                ARMBAT_LOG_ERROR("Armbat", "jni: no guest room for a %llu-byte array copy",
                                 static_cast<unsigned long long>(bytes));
            }
            return false;
        }
        auto* header = reinterpret_cast<std::uint32_t*>(arena.Ptr(guest));
        header[0] = 0;  // class: the guest never reads it, only the payload
        header[1] = 0;  // lock word
        header[2] = static_cast<std::uint32_t>(length);
        header[3] = 0;  // padding that puts the payload at +16
        entry.mirror = guest;
        entry.mirror_length = static_cast<std::uint32_t>(length);
        entry.mirror_kind = kind;
        mirror_slots.emplace(guest, index);
        // The copy starts as whatever Java holds now, and the guest is about to
        // be handed it; from here on the guest may write into it.
        CopyArrayData(env, entry.object, kind, guest, entry.mirror_length, true);
        entry.mirror_dirty = true;
        return true;
    }

    // Caller holds refs_mutex. Gives an array the copy the guest expects and
    // answers with its address, or 0 when the array cannot be mirrored.
    std::uint32_t EnsureArrayMirrorLocked(JNIEnv* env, std::uint32_t index, char kind) {
        Ref& entry = refs[index - 1];
        if (entry.mirror != 0) {
            if (entry.mirror_kind != kind) {
                return 0;
            }
            // Java may have changed the array since the guest last saw it, but
            // only while the guest holds no writes of its own.
            if (!entry.mirror_dirty) {
                CopyArrayData(env, entry.object, kind, entry.mirror, entry.mirror_length, true);
            }
            entry.mirror_dirty = true;
            return entry.mirror;
        }
        if (!CreateMirrorLocked(env, index, kind)) {
            return 0;
        }
        return entry.mirror;
    }

    // Caller holds refs_mutex. Gives a reference made from another one the same
    // kind of copy: the guest treats every reference to an array as a Dalvik
    // object pointer, so one left as an index would fault on first use.
    void AdoptMirrorLocked(JNIEnv* env, std::uint32_t source, std::uint32_t index) {
        std::uint32_t from = 0;
        if (!IndexLocked(source, &from)) {
            return;
        }
        const Ref& parent = refs[from - 1];
        if (parent.mirror == 0) {
            return;
        }
        CreateMirrorLocked(env, index, parent.mirror_kind);
    }

    // Hands the guest's writes back to Java before Java sees the object. Only a
    // copy the guest was given since the last flush can hold anything newer
    // than Java's object; one nobody touched is left alone.
    void FlushMirror(std::uint32_t handle) {
        JNIEnv* env = HostEnv();
        if (env == nullptr || env->ExceptionCheck()) {
            return;
        }
        const std::lock_guard lock(refs_mutex);
        std::uint32_t index = 0;
        if (!IndexLocked(handle, &index)) {
            return;
        }
        Ref& entry = refs[index - 1];
        if (entry.mirror == 0 || entry.mirror_kind == 0 || !entry.mirror_dirty) {
            return;
        }
        CopyArrayData(env, entry.object, entry.mirror_kind, entry.mirror, entry.mirror_length,
                      false);
        entry.mirror_dirty = false;
    }

    // The arrays a native call was handed live in its frame, and the guest may
    // have written into their copies instead of going through Set*ArrayRegion.
    // Java reads those objects as soon as the native returns, so the copies of
    // this call -- and only this call -- go back before it does.
    void FlushFrameMirrors(std::size_t base) {
        JNIEnv* env = HostEnv();
        if (env == nullptr || env->ExceptionCheck()) {
            return;
        }
        const std::lock_guard lock(refs_mutex);
        if (base >= g_local_frames.size()) {
            return;
        }
        for (const PendingRef& pending : g_local_frames[base]) {
            std::uint32_t index = 0;
            if (!IndexLocked(pending.handle, &index)) {
                continue;
            }
            Ref& entry = refs[index - 1];
            if (entry.mirror == 0 || entry.mirror_kind == 0 || !entry.mirror_dirty) {
                continue;
            }
            CopyArrayData(env, entry.object, entry.mirror_kind, entry.mirror,
                          entry.mirror_length, false);
            entry.mirror_dirty = false;
        }
    }

    // Java now holds newer contents than the guest copy: the guest wrote the
    // array through a JNI call and expects Java's object, not its own copy, to
    // be the result. A later flush must not undo that write.
    void MarkMirrorClean(std::uint32_t handle) {
        const std::lock_guard lock(refs_mutex);
        std::uint32_t index = 0;
        if (!IndexLocked(handle, &index)) {
            return;
        }
        refs[index - 1].mirror_dirty = false;
    }

    // Frees one handle. A handle of the other kind was not ours to free: the
    // guest is deleting a reference it never owned. A generation of zero means
    // "whatever occupies the slot now", which is what an explicit
    // DeleteLocalRef/DeleteGlobalRef from the guest asks for.
    void ReleaseRef(std::uint32_t handle, bool guest_owned, std::uint32_t generation = 0) {
        JNIEnv* env = HostEnv();
        if (env == nullptr) {
            return;
        }
        const std::lock_guard lock(refs_mutex);
        ReleaseRefLocked(handle, guest_owned, generation);
    }

    // Caller holds refs_mutex. A local reference leaves the live count as it
    // goes: the budget is about how many are alive, not how many were ever made.
    void ReleaseRefLocked(std::uint32_t handle, bool guest_owned,
                          std::uint32_t generation = 0) {
        JNIEnv* env = HostEnv();
        std::uint32_t index = 0;
        if (env == nullptr || !IndexLocked(handle, &index)) {
            return;
        }
        Ref& entry = refs[index - 1];
        if (entry.object == nullptr || entry.guest_owned != guest_owned) {
            return;
        }
        if (generation != 0 && entry.generation != generation) {
            return;
        }
        if (entry.bytes != 0) {
            // Under refs_mutex, so the counter is only ever changed by one thread
            // at a time; the read-modify-write cannot lose another release.
            const std::size_t tracked = local_ref_bytes.load(std::memory_order_relaxed);
            local_ref_bytes.store(tracked >= entry.bytes ? tracked - entry.bytes : 0,
                                  std::memory_order_relaxed);
        }
        if (entry.mirror != 0) {
            mirror_slots.erase(entry.mirror);
            container.Heap().Release(entry.mirror);
        }
        env->DeleteGlobalRef(entry.object);
        ref_ids.erase(entry.object);
        entry = Ref{};
        if (!guest_owned) {
            const std::size_t live = local_ref_count.load(std::memory_order_relaxed);
            if (live > 0) {
                local_ref_count.store(live - 1, std::memory_order_relaxed);
            }
        }
        // The slot is deliberately not recycled. A guest that keeps a handle
        // past the call that made it is broken, and the cheapest way to say so
        // is a null reference: a recycled slot would hand it a live but
        // unrelated object, which reads as a random type error deep inside the
        // app. The table grows by one Ref per handle the guest asked for, which
        // a normal session never notices.
        (void)free_refs;
    }

    // A reference the guest deletes is released when the call that deleted it
    // returns, not at the delete itself. Unity's proxy return deletes the boxed
    // result and then hands the same reference back to Java; a device without
    // CheckJNI reads the freed slot and gets away with it, so the container has
    // to keep the reference alive until the call is over.
    //
    // Only the thread's last kDeferredDeletes deletions are held that way; an
    // older one is released now, as a device does at the delete. Fieldrunners 2
    // makes and deletes ~48000 arrays inside one update() call while loading,
    // and holding them all filled ART's global reference table. The frame keeps
    // its entry; the generation makes its release at the end of the call a
    // no-op.
    void MarkDeleted(std::uint32_t handle, bool guest_owned) {
        const std::lock_guard lock(refs_mutex);
        std::uint32_t index = 0;
        if (!IndexLocked(handle, &index)) {
            return;
        }
        Ref& entry = refs[index - 1];
        if (entry.object == nullptr || entry.guest_owned != guest_owned || entry.deleted) {
            return;
        }
        entry.deleted = true;
        ref_ids.erase(entry.object);
        if (!g_local_frames.empty()) {
            const PendingRef deleted{index, entry.generation, guest_owned};
            g_local_frames.back().push_back(deleted);
            g_deleted_refs.Defer(deleted, [this](const PendingRef& oldest) {
                // An inner call may have ended and released it already.
                const Ref& held = refs[oldest.handle - 1];
                if (held.object != nullptr && held.generation == oldest.generation) {
                    ReleaseRefLocked(oldest.handle, oldest.guest_owned, oldest.generation);
                }
            });
            return;
        }
        ReleaseRefLocked(index, guest_owned, entry.generation);
    }

    // Drops the local references the guest stopped using once its list is over
    // budget, oldest first. Pure global references are never touched: the guest
    // owns those. Nothing is dropped while the guest holds fewer than the budget,
    // so a normal session never sees this run at all.
    void TrimLocalRefs() {
        // Trimmed only once the table is well past the budget, so the scan is
        // rare: a call that runs every time the count sits at the limit turns
        // the whole JNI path into a table walk. The history list is compacted
        // on its own, larger limit: released slots stay in it until then.
        static constexpr std::size_t kSlack = 4096;
        static constexpr std::size_t kListLimit = 65536;
        const std::size_t live_now = local_ref_count.load(std::memory_order_relaxed);
        const bool over_budget = live_now > kLocalRefBudget + kSlack;
        // Memory, not the count, is what an image-sized array spends: a thousand
        // of them sit far below the count budget and still fill the heap.
        const bool over_bytes =
            local_ref_bytes.load(std::memory_order_relaxed) > kLocalRefBytes;
        const bool over_list =
            local_ref_history.load(std::memory_order_relaxed) > kListLimit;
        if (!over_budget && !over_bytes && !over_list) {
            return;
        }
        // A pass that dropped nothing left the list where it was, and running
        // the walk again on the next call would cost the whole list for an
        // answer that cannot change until something is added to it.
        if (!over_list &&
            local_ref_count.load(std::memory_order_relaxed) <= trim_live_watermark &&
            local_ref_bytes.load(std::memory_order_relaxed) <= trim_bytes_watermark) {
            return;
        }
        std::size_t kept_count = 0;
        std::size_t dropped_count = 0;
        dropped_refs_.clear();
        {
            const std::lock_guard lock(refs_mutex);
            // One pass, in place: the list keeps its order (creation order) and
            // the dropped handles are released below the same lock.
            std::size_t write = 0;
            const std::size_t recent = over_bytes ? kLocalRefRecentLarge : kLocalRefRecent;
            const std::size_t recent_from =
                local_refs.size() > recent ? local_refs.size() - recent : 0;
            for (std::size_t i = 0; i < local_refs.size(); ++i) {
                const std::uint32_t handle = local_refs[i];
                if (handle == 0 || handle > refs.size()) {
                    continue;
                }
                Ref& entry = refs[handle - 1];
                if (entry.object == nullptr || entry.guest_owned) {
                    continue;   // already released by the guest
                }
                if (entry.frame_owned) {
                    // The native call that made it owns it and hands it back when
                    // it returns. Retiring it here would answer the guest's next
                    // use of that handle with a null, which is how a file the
                    // guest has already read turns into garbage in its parser.
                    local_refs[write++] = handle;
                    continue;
                }
                // A compaction pass drops nothing: only a table over budget may
                // retire a reference the guest has not resolved lately.
                if ((!over_budget && !over_bytes) || i >= recent_from || entry.touched) {
                    entry.touched = false;
                    local_refs[write++] = handle;
                } else {
                    dropped_refs_.push_back(handle);
                }
            }
            local_refs.resize(write);
            for (const std::uint32_t handle : dropped_refs_) {
                ReleaseRefLocked(handle, false);
            }
            kept_count = local_refs.size();
            dropped_count = dropped_refs_.size();
            local_ref_count.store(kept_count, std::memory_order_relaxed);
            local_ref_history.store(kept_count, std::memory_order_relaxed);
            trim_live_watermark = kept_count;
            trim_bytes_watermark = local_ref_bytes.load(std::memory_order_relaxed);
            // A reference the guest released itself leaves a dead handle in this
            // thread's exit list. Compact it so a long session does not keep a
            // word per handle it ever made.
            if (g_thread_refs.size() > 1024) {
                std::size_t keep = 0;
                for (const std::uint32_t handle : g_thread_refs) {
                    const bool live = handle != 0 && handle <= refs.size() &&
                                      refs[handle - 1].object != nullptr;
                    if (live) {
                        g_thread_refs[keep++] = handle;
                    }
                }
                g_thread_refs.resize(keep);
            }
        }
        if (dropped_count != 0 && LogAllowed("jni-budget", 8)) {
            ARMBAT_LOG_INFO("Armbat",
                            "jni: released %zu local references the guest never deleted (%zu "
                            "kept, %zu KiB of objects still held)",
                            dropped_count, kept_count,
                            local_ref_bytes.load(std::memory_order_relaxed) / 1024);
        }
    }

    // Drops the references this thread made and the guest never deleted. A
    // native activity's own thread never returns to Java, so this is the only
    // point at which its references -- an image-sized array per loaded file --
    // can be handed back; the platform does the same at DetachCurrentThread.
    void ReleaseThreadRefs() {
        if (g_thread_refs.empty()) {
            return;
        }
        std::vector<std::uint32_t> handles;
        handles.swap(g_thread_refs);
        JNIEnv* env = HostEnv();
        if (env == nullptr) {
            return;
        }
        const std::lock_guard lock(refs_mutex);
        for (const std::uint32_t handle : handles) {
            ReleaseRefLocked(handle, false);
        }
    }

    // Drops every reference the native call that just returned had handed out.
    // Without this each proxy callback left a Method, an Object[], a Long and a
    // Class behind until ART's global table overflowed. `base` is the depth the
    // call started at: a guest that pushed a frame and never popped it is
    // cleaned up here as well, and its references cannot outlive the call's.
    void ReleaseLocalFrame(std::size_t base) {
        while (g_local_frames.size() > base) {
            std::vector<PendingRef> pending = std::move(g_local_frames.back());
            g_local_frames.pop_back();
            for (const PendingRef& ref : pending) {
                ReleaseRef(ref.handle, ref.guest_owned, ref.generation);
            }
        }
        if (g_local_frames.empty()) {
            // Every deferred deletion sat on one of the frames just released.
            g_deleted_refs.Clear();
        }
    }

    // Takes the returned handle out of the call's frame: it must stay valid one
    // step longer than everything else this call created, because ART turns it
    // into a Java value after the call returns.
    void DeferReturn(std::uint32_t handle) {
        if (handle == 0 || g_local_frames.empty()) {
            return;
        }
        // The frame holds slots, the guest answers with whatever it was given:
        // a slot for an object, the copy address for a mirrored array.
        std::uint32_t index = 0;
        {
            const std::lock_guard lock(refs_mutex);
            if (!IndexLocked(handle, &index)) {
                return;
            }
        }
        std::vector<PendingRef>& frame = g_local_frames.back();
        bool found = false;
        for (auto it = frame.begin(); it != frame.end();) {
            if (it->handle == index) {
                g_deferred_return = *it;
                it = frame.erase(it);
                found = true;
                continue;
            }
            ++it;
        }
        (void)found;
    }

    jobject Resolve(std::uint32_t handle) const {
        const std::lock_guard lock(refs_mutex);
        std::uint32_t index = 0;
        if (!IndexLocked(handle, &index)) {
            if (handle != 0) {
                ARMBAT_LOG_ERROR("Armbat",
                                    "jni: #%zu at 0x%08x has a bad handle %u (refs=%zu)",
                                    current_env_index, current_env_lr, handle, refs.size());
            }
            return nullptr;
        }
        refs[index - 1].touched = true;
        return refs[index - 1].object;
    }

    // The bridge never hands out a pointer into Java's own string: every block
    // is a guest copy, so isCopy is always true. Answering it is not optional --
    // native code may keep the block (or skip setting up state) only when the
    // flag says the call copied, and that decision is what the flag is for.
    void WriteIsCopy(HleCall& call) {
        if (call.Arg(2) != 0) {
            const std::uint8_t is_copy = 1;
            call.CopyOut(call.Arg(2), &is_copy, 1);
        }
    }

    // What kind of reference a guest handle names. Every handle the bridge hands
    // out is backed by a global reference, so the answer is the kind the guest
    // asked for: a global when it made one itself, a local otherwise.
    jint RefType(std::uint32_t handle) const {
        const std::lock_guard lock(refs_mutex);
        std::uint32_t index = 0;
        if (!IndexLocked(handle, &index) || refs[index - 1].object == nullptr) {
            return JNIInvalidRefType;
        }
        return refs[index - 1].guest_owned ? JNIGlobalRefType : JNILocalRefType;
    }

    // ---- guest tables -----------------------------------------------------

    std::uint32_t MakeTrap(std::uint32_t svc) {
        const std::uint32_t stub = imports.AllocateData(8);
        if (stub == 0) {
            return 0;
        }
        auto* code = reinterpret_cast<std::uint32_t*>(arena.Ptr(stub));
        code[0] = 0xEF000000u | (svc & 0x00FFFFFFu);
        code[1] = 0xE12FFF1Eu;  // bx lr
        return stub;
    }

    std::uint32_t BuildTable(std::uint32_t base, std::size_t count) {
        const std::uint32_t table = imports.AllocateData(static_cast<std::uint32_t>((4 + count) * 4));
        if (table == 0) {
            return 0;
        }
        auto* slots = reinterpret_cast<std::uint32_t*>(arena.Ptr(table));
        // Element n of the array is function n of the interface: the guest
        // indexes the table directly, and a trap must dispatch the handler
        // registered under that same number.
        for (std::size_t i = 0; i < count; ++i) {
            slots[i] = MakeTrap(base + static_cast<std::uint32_t>(i));
        }
        return table;
    }

    // ---- direct buffers ---------------------------------------------------

    // Finds a spent mirror with a block that fits, smallest first; caller holds mirrors_mutex.
    // The block stays in the mirror table so a stale guest address never overlaps heap.
    DirectMirror* SpentMirror(JNIEnv* env, std::uint64_t bytes_needed) {
        DirectMirror* best = nullptr;
        for (DirectMirror& mirror : mirrors) {
            if (mirror.handed_out || mirror.block < bytes_needed || mirror.host == nullptr) {
                continue;
            }
            if (best != nullptr && mirror.block >= best->block) {
                continue;
            }
            // Every page is asked: a short copy speaks only for the page it stopped at.
            if (!NothingReachable(mirror.host, static_cast<std::size_t>(mirror.capacity))) {
                continue;
            }
            best = &mirror;
            if (mirror.block == bytes_needed) {
                break;
            }
        }
        if (best == nullptr) {
            return nullptr;
        }
        if (best->ref != nullptr) {
            env->DeleteGlobalRef(best->ref);
            best->ref = nullptr;
        }
        return best;
    }

    // Bump-allocates a page-aligned block for a pinned mirror; caller holds
    // mirrors_mutex. Blocks are mapped once and never unmapped.
    std::uint32_t AllocateMirrorBlock(std::uint64_t bytes, std::uint64_t* block) {
        const std::uint64_t rounded = (bytes + kMirrorBlockAlign - 1) & ~(kMirrorBlockAlign - 1);
        if (bytes == 0 || rounded < bytes ||
            rounded > static_cast<std::uint64_t>(GuestArena::kMirrorEnd) - mirror_next) {
            return 0;
        }
        const std::uint32_t guest = mirror_next;
        if (!arena.MapReserved(guest, rounded)) {
            return 0;
        }
        mirror_next += static_cast<std::uint32_t>(rounded);
        *block = rounded;
        return guest;
    }

    // The arena address of a direct buffer's contents. A buffer that already
    // lives in the arena (one the guest made with NewDirectByteBuffer) answers
    // with its own offset; a buffer Java allocated is copied into an arena block
    // the guest can read, and remembered so the copy is written back before Java
    // looks at it again.
    //
    // Copying in on every request, not once per buffer, is what keeps the two
    // sides in step: Java refills its buffer between two native calls, and the
    // guest has to see the bytes Java put there. A buffer of the same size that
    // the collector frees and the allocator reuses is the same memory, so the
    // existing mirror is refreshed and reused instead of leaking a new one.
    std::uint32_t DirectBufferAddress(JNIEnv* env, jobject buffer) {
        auto* host = static_cast<std::byte*>(env->GetDirectBufferAddress(buffer));
        if (host == nullptr) {
            return 0;
        }
        const auto bytes = reinterpret_cast<std::uintptr_t>(host);
        const auto base = reinterpret_cast<std::uintptr_t>(arena.Base());
        if (bytes >= base && bytes < base + arena.Size()) {
            return static_cast<std::uint32_t>(bytes - base);
        }
        const jlong capacity = env->GetDirectBufferCapacity(buffer);
        if (capacity <= 0) {
            return 0;
        }
        const std::uint64_t bytes_needed = DirectBufferBytes(env, buffer, capacity);
        if (bytes_needed == 0 || bytes_needed > 0x7fffffffULL) {
            return 0;
        }
        static std::atomic<int> big{0};
        if (bytes_needed >= 65536 && big.fetch_add(1, std::memory_order_relaxed) < 8) {
            ARMBAT_LOG_INFO("Armbat", "jni: direct buffer mirror %llu bytes",
                            static_cast<unsigned long long>(bytes_needed));
        }
        const std::uintptr_t thread = MirrorThread();
        const std::lock_guard lock(mirrors_mutex);
        for (DirectMirror& mirror : mirrors) {
            if (mirror.host != host || mirror.capacity != bytes_needed || mirror.owner != thread) {
                continue;
            }
            // One the last boundary could not finish writing back is still
            // handed out, and its undelivered bytes are the guest's.
            const std::size_t java_owned = JavaOwned(mirror);
            mirror.handed_out = true;
            mirror.written = 0;
            ++mirror_pending;
            if (const ForeignCopy copied =
                    CopyForeign(arena.Ptr(mirror.guest), host, java_owned, true);
                copied.moved < java_owned) {
                NoteRefreshShort(mirror, copied.moved, java_owned);
            }
            mirror_owned = true;
            return mirror.guest;
        }
        auto reuse = [&](DirectMirror* spent, jobject held) -> std::uint32_t {
            if (LogAllowed("mirror-reuse", 8)) {
                ARMBAT_LOG_INFO("Armbat",
                                "jni: reusing a spent %llu-byte direct buffer mirror "
                                "for a %llu-byte buffer",
                                static_cast<unsigned long long>(spent->block),
                                static_cast<unsigned long long>(bytes_needed));
            }
            spent->ref = held;
            spent->host = host;
            spent->capacity = bytes_needed;
            spent->handed_out = true;
            spent->owner = thread;
            spent->written = 0;
            mirror_owned = true;
            const std::size_t moved =
                CopyForeign(arena.Ptr(spent->guest), host,
                            static_cast<std::size_t>(bytes_needed), true).moved;
            if (moved < spent->block) {
                // Clear the unfilled part and the block's tail so no bytes
                // from the old buffer remain readable through a stale address.
                std::memset(arena.Ptr(spent->guest) + moved, 0,
                            static_cast<std::size_t>(spent->block) - moved);
            }
            ++mirror_pending;
            return spent->guest;
        };
        // Hold the buffer before taking a block so a failed reference does not consume it.
        jobject kept = env->NewGlobalRef(buffer);
        if (kept == nullptr) {
            return 0;
        }
        const bool at_limit = mirrors.size() >= kMirrorLimit;
        std::uint64_t block = 0;
        const std::uint32_t guest = at_limit ? 0 : AllocateMirrorBlock(bytes_needed, &block);
        if (guest == 0) {
            // Reuse only when the bump allocator or mirror table has no room.
            if (DirectMirror* spent = SpentMirror(env, bytes_needed); spent != nullptr) {
                return reuse(spent, kept);
            }
            env->DeleteGlobalRef(kept);
            // Answering null is what the old code did for every host buffer, and
            // the guest dereferences it; there is nothing better to hand out.
            if (!mirror_refused) {
                mirror_refused = true;
                ARMBAT_LOG_WARN("Armbat",
                                at_limit ? "jni: %lld-byte direct buffer: the mirror table is full"
                                         : "jni: no arena room to mirror a %lld-byte direct buffer",
                                static_cast<long long>(bytes_needed));
            }
            return 0;
        }
        // The buffer is held for as long as its copy is reachable: the collector
        // frees the host memory as soon as the Java side lets go of it, and the
        // flush writes straight into that memory.
        const std::size_t moved =
            CopyForeign(arena.Ptr(guest), host, static_cast<std::size_t>(bytes_needed), true)
                .moved;
        if (moved < bytes_needed) {
            // Fresh pages are already zero past this; the first refresh retries it.
            std::memset(arena.Ptr(guest) + moved, 0,
                        static_cast<std::size_t>(bytes_needed) - moved);
        }
        mirrors.push_back(
            DirectMirror{kept, host, guest, bytes_needed, block, true, MirrorThread()});
        mirror_count.store(mirrors.size(), std::memory_order_release);
        mirror_owned = true;
        ++mirror_pending;
        return guest;
    }

    // JNI counts a direct buffer's capacity in elements, not bytes: an IntBuffer
    // of 4096 names a 16 KiB region. A guest native that receives one writes
    // four bytes per element, so a mirror sized by the capacity alone would be
    // overrun. The class name is the only place the element width is visible.
    std::uint64_t DirectBufferBytes(JNIEnv* env, jobject buffer, jlong capacity) {
        const std::uint64_t elements = static_cast<std::uint64_t>(capacity);
        jclass type = env->GetObjectClass(buffer);
        if (type == nullptr) {
            return elements;
        }
        const std::string name = ClassDescriptor(env, type);
        env->DeleteLocalRef(type);
        std::uint64_t width = 1;
        if (name.find("Buffer") != std::string::npos) {
            if (name.find("ShortBuffer") != std::string::npos ||
                name.find("CharBuffer") != std::string::npos) {
                width = 2;
            } else if (name.find("IntBuffer") != std::string::npos ||
                       name.find("FloatBuffer") != std::string::npos) {
                width = 4;
            } else if (name.find("LongBuffer") != std::string::npos ||
                       name.find("DoubleBuffer") != std::string::npos) {
                width = 8;
            }
        }
        return elements * width;
    }

    // Says once in a while that a refresh stopped short. The arena keeps what
    // it had past that point, and the next refresh asks again.
    void NoteRefreshShort(const DirectMirror& mirror, std::size_t moved, std::size_t wanted) {
        if (LogAllowed("jni-mirror-refresh", 8)) {
            ARMBAT_LOG_WARN("Armbat",
                            "jni: refresh of a %llu-byte direct buffer mirror stopped at %zu "
                            "of %zu",
                            static_cast<unsigned long long>(mirror.capacity), moved, wanted);
        }
    }

    // Delivers what the guest was handed, from where the last attempt stopped.
    // Answers true once nothing is left to deliver, or nowhere is left to
    // deliver it, and false to keep the mirror handed out for the next boundary.
    //
    // A page that stops the write is asked whether it can be read. One that
    // can is taken as mapped without write access: native code could not have
    // written it either, so it is Java's as it stands and the write carries on
    // past it, where holding it would stop every later refresh of that part.
    // One that cannot be read says nothing about the rest of the range. The
    // mirror is released only once no page of it can be reached: the buffer is
    // gone and the guest's bytes have nowhere left to go. While any of it is
    // still there the buffer is alive and the rest may come back, so it is
    // held, as it is when the kernel refused the copy, since neither says the
    // owner has let go.
    bool WriteBack(DirectMirror& mirror) {
        const auto capacity = static_cast<std::size_t>(mirror.capacity);
        while (mirror.written < capacity) {
            const auto from = static_cast<std::size_t>(mirror.written);
            const std::size_t left = capacity - from;
            const ForeignCopy copied =
                CopyForeign(arena.Ptr(mirror.guest) + from, mirror.host + from, left, false);
            mirror.written += copied.moved;
            if (copied.moved == left) {
                return true;
            }
            if (!copied.unreachable) {
                return false;
            }
            std::byte* const stop = mirror.host + mirror.written;
            const std::size_t rest = left - copied.moved;
            const std::size_t page = std::min(ToNextPage(stop), rest);
            std::byte probe{};
            const ForeignCopy look = CopyForeign(&probe, stop, 1, true);
            if (look.moved == 1) {
                mirror.written += page;
                continue;
            }
            const bool gone = look.unreachable && NothingReachable(mirror.host, capacity);
            if (LogAllowed("jni-mirror-writeback", 8)) {
                ARMBAT_LOG_WARN("Armbat",
                                "jni: write back of a %llu-byte direct buffer mirror stopped at "
                                "%llu, %s",
                                static_cast<unsigned long long>(mirror.capacity),
                                static_cast<unsigned long long>(mirror.written),
                                gone ? "no page of it can be reached, released"
                                     : "held for the next boundary");
            }
            return gone;
        }
        return true;
    }

    // Writes back the mirrored buffers the guest was handed that are not yet
    // fully delivered. Called where control passes to Java: at the end of a
    // native method Java called and before a Java method the guest calls.
    // Without a boundary the guest's writes would stay in the arena copy and
    // Java would read the data from before them; a buffer nobody asked for
    // since the last boundary is left alone, because Java may have refilled it
    // in the meantime.
    void FlushDirectBuffers() {
        if (mirror_pending == 0) {
            return;
        }
        const std::uintptr_t thread = MirrorThread();
        const std::lock_guard lock(mirrors_mutex);
        std::size_t still_held = 0;
        for (DirectMirror& mirror : mirrors) {
            if (!mirror.handed_out || mirror.owner != thread) {
                continue;
            }
            // A mirror held back stays handed out, so no refresh lands on the
            // bytes that did not get through.
            if (!WriteBack(mirror)) {
                ++still_held;
                continue;
            }
            mirror.handed_out = false;
            mirror.written = 0;
        }
        mirror_pending = still_held;
    }

    // Refreshes the arena copies from Java's memory. Called where control passes
    // back to the guest: Java refills a direct buffer between two native calls,
    // and a guest that cached the address of a mirror would otherwise keep
    // reading the bytes from before the refill forever. Only the part whose
    // newest bytes are Java's is copied: a mirror the guest was handed since the
    // last flush keeps what the guest wrote until it has been delivered.
    void RefreshDirectBuffers() {
        if (mirror_count.load(std::memory_order_acquire) == 0 || !mirror_owned) {
            return;
        }
        const std::uintptr_t thread = MirrorThread();
        const std::lock_guard lock(mirrors_mutex);
        for (DirectMirror& mirror : mirrors) {
            // Each mirror belongs to the thread whose guest code asked for it;
            // refreshing another thread's copy only races with its owner.
            if (mirror.owner != thread) {
                continue;
            }
            const std::size_t java_owned = JavaOwned(mirror);
            if (const ForeignCopy copied =
                    CopyForeign(arena.Ptr(mirror.guest), mirror.host, java_owned, true);
                copied.moved < java_owned) {
                NoteRefreshShort(mirror, copied.moved, java_owned);
            }
        }
    }

    bool Prepare(std::string* error) {
        jni_calls.assign(kJniTableSize, nullptr);
        seen = std::make_unique<std::atomic_bool[]>(kJniTableSize);
        vm_calls.assign(8, nullptr);
        warned = std::make_unique<std::atomic_bool[]>(kJniTableSize);
        // The native table's storage is fixed here: every entry the guest can call
        // is then in place for good, and registration only fills the next slot.
        natives.reserve(kTrampolineCount);
        method_slots = std::make_unique<std::atomic<MethodRef*>[]>(kMaxMethods);
        field_slots = std::make_unique<std::atomic<FieldRef*>[]>(kMaxFields);

        const std::uint32_t env_table = BuildTable(kJniEnvBase, kJniTableSize);
        if (env_table == 0) {
            *error = "cannot build the guest JNIEnv table";
            return false;
        }
        env_pointer = imports.AllocateData(4);
        *reinterpret_cast<std::uint32_t*>(arena.Ptr(env_pointer)) = env_table;

        const std::uint32_t vm_table = BuildTable(kJniVmBase, vm_calls.size());
        if (vm_table == 0) {
            *error = "cannot build the guest JavaVM table";
            return false;
        }
        vm_pointer = imports.AllocateData(4);
        *reinterpret_cast<std::uint32_t*>(arena.Ptr(vm_pointer)) = vm_table;

        void* code = mmap(nullptr, kTrampolineStride * kTrampolineCount, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (code == MAP_FAILED) {
            *error = "cannot reserve trampolines";
            return false;
        }
        trampolines = static_cast<std::uint8_t*>(code);
        ARMBAT_LOG_INFO("Armbat",
                            "jni: trampolines at %p (%zu x %zu bytes)", code,
                            static_cast<std::size_t>(kTrampolineCount),
                            static_cast<std::size_t>(kTrampolineStride));

        InstallFunctions();
        return true;
    }

    // ---- host side of the guest environment --------------------------------

    void InstallFunctions() {
        const auto add = [this](std::size_t index, std::function<void(HleCall&)> function) {
            if (index < jni_calls.size()) {
                jni_calls[index] = std::move(function);
            }
        };
        const auto add_vm = [this](std::size_t index, std::function<void(HleCall&)> function) {
            if (index < vm_calls.size()) {
                vm_calls[index] = std::move(function);
            }
        };

        add(JNI_IDX(GetVersion), [](HleCall& call) { call.Return(JNI_VERSION_1_6); });

        add(JNI_IDX(FindClass), [this](HleCall& call) {
            const std::string name = ArgString(call, call.Arg(1));
            const jclass type = GuestClass(name);
            if (type == nullptr) {
                ARMBAT_LOG_INFO("Armbat", "jni: no class %s from %s", name.c_str(),
                                    armbat::DescribeGuestAddress(current_env_lr).c_str());
            }
            // A class is an anchor: native code keeps the reference it got here
            // and looks methods up through it much later, so the handle must not
            // die with this call. One handle per class, deduplicated.
            call.Return(PersistentHandle(HostEnv(), type));
        });

        // Defining a class from a guest byte array needs the guest's own class
        // loader to accept it, which this bridge cannot do: the loader lives on
        // the Java side and the bytes are the guest's. Answering null is what a
        // refused definition does, and the guest gets an exception-free failure
        // it can see.
        add(JNI_IDX(DefineClass), [](HleCall& call) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                ARMBAT_LOG_WARN("Armbat", "jni: DefineClass is not supported, answering null");
            }
            call.Return(0);
        });

        // JNI has no return value here and neither does the platform: the process
        // ends. Doing the same keeps a guest that reports an unrecoverable state
        // from continuing on top of whatever it corrupted.
        add(JNI_IDX(FatalError), [](HleCall& call) {
            const std::string message = ArgString(call, call.Arg(1));
            ARMBAT_LOG_ERROR("Armbat", "jni: FatalError: %s", message.c_str());
            std::abort();
        });

        add(JNI_IDX(GetObjectClass), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobject object = Resolve(call.Arg(1));
            if (object == nullptr) {
                call.Return(0);
                return;
            }
            // Same reason as FindClass: the engine caches the class it gets
            // here and asks for method ids through it on later frames.
            call.Return(PersistentHandle(env, env->GetObjectClass(object)));
        });

        add(JNI_IDX(GetSuperclass), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(PersistentHandle(env, env->GetSuperclass(type)));
        });

        add(JNI_IDX(IsAssignableFrom), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            call.Return(env->IsAssignableFrom(static_cast<jclass>(Resolve(call.Arg(1))),
                                              static_cast<jclass>(Resolve(call.Arg(2))))
                            ? 1
                            : 0);
        });

        add(JNI_IDX(IsInstanceOf), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            call.Return(env->IsInstanceOf(Resolve(call.Arg(1)),
                                          static_cast<jclass>(Resolve(call.Arg(2))))
                            ? 1
                            : 0);
        });

        add(JNI_IDX(IsSameObject), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            call.Return(env->IsSameObject(Resolve(call.Arg(1)), Resolve(call.Arg(2))) ? 1 : 0);
        });

        add(JNI_IDX(NewGlobalRef), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobject object = Resolve(call.Arg(1));
            if (object == nullptr) {
                call.Return(0);
                return;
            }
            // The guest owns this one until DeleteGlobalRef, so it must not be
            // collected with the locals of the call that created it.
            jobject global = env->NewGlobalRef(object);
            if (global == nullptr) {
                call.Return(0);
                return;
            }
            const std::lock_guard lock(refs_mutex);
            const std::uint32_t handle = InsertRef(global, true);
            ref_ids.emplace(global, handle);
            AdoptMirrorLocked(env, call.Arg(1), handle);
            call.Return(VisibleLocked(handle));
        });
        add(JNI_IDX(NewLocalRef), [this](HleCall& call) {
            // A JNI reference has a lifetime of its own: deleting the one this
            // was made from must not take it with it. Handle() keys its table by
            // object and would answer with the very handle the guest passed in,
            // so the copy gets an entry and a global reference of its own.
            JNIEnv* env = HostEnv();
            jobject object = Resolve(call.Arg(1));
            if (object == nullptr) {
                call.Return(0);
                return;
            }
            jobject copy = env->NewGlobalRef(object);
            if (copy == nullptr) {
                call.Return(0);
                return;
            }
            const std::lock_guard lock(refs_mutex);
            const std::uint32_t handle = InsertRef(copy, false);
            // Not registered in ref_ids on purpose: that table answers one
            // handle per host reference, and this entry owns a reference of its
            // own that its own release has to delete.
            TrackLocal(handle);
            AdoptMirrorLocked(env, call.Arg(1), handle);
            call.Return(VisibleLocked(handle));
        });
        add(JNI_IDX(DeleteGlobalRef), [this](HleCall& call) {
            MarkDeleted(call.Arg(1), true);
        });
        add(JNI_IDX(DeleteLocalRef), [this](HleCall& call) {
            MarkDeleted(call.Arg(1), false);
        });
        // A weak reference that never clears still satisfies the contract: the
        // cost of answering with a strong one is that the object lives until the
        // guest deletes it, and nothing here can observe the difference.
        add(JNI_IDX(NewWeakGlobalRef), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobject object = Resolve(call.Arg(1));
            if (object == nullptr) {
                call.Return(0);
                return;
            }
            jobject global = env->NewGlobalRef(object);
            if (global == nullptr) {
                call.Return(0);
                return;
            }
            const std::lock_guard lock(refs_mutex);
            const std::uint32_t handle = InsertRef(global, true);
            ref_ids.emplace(global, handle);
            AdoptMirrorLocked(env, call.Arg(1), handle);
            call.Return(VisibleLocked(handle));
        });
        add(JNI_IDX(DeleteWeakGlobalRef), [this](HleCall& call) {
            MarkDeleted(call.Arg(1), true);
        });
        add(JNI_IDX(GetObjectRefType), [this](HleCall& call) {
            call.Return(static_cast<std::uint32_t>(RefType(call.Arg(1))));
        });
        add(JNI_IDX(EnsureLocalCapacity), [](HleCall& call) {
            // The table is a map of host globals, not ART's fixed local table, so
            // nothing has to be reserved; answering JNI_OK is the truth here.
            call.Return(static_cast<std::uint32_t>(JNI_OK));
        });
        add(JNI_IDX(PushLocalFrame), [](HleCall& call) {
            // A frame of the guest's own: everything it creates until the pop is
            // released there, the way ART releases it. Without it a routine that
            // counts on the frame -- native input code builds a couple of arrays
            // per event and relies on exactly this -- leaves every reference
            // behind until the global table overflows. The requested capacity is
            // not needed: the frame grows with what the guest makes.
            g_local_frames.emplace_back();
            call.Return(static_cast<std::uint32_t>(JNI_OK));
        });
        add(JNI_IDX(PopLocalFrame), [this](HleCall& call) {
            // PopLocalFrame returns the object it was asked to keep, and that one
            // must outlive the frame it came from: it is handed back in the frame
            // below, which is where a device puts it too.
            JNIEnv* env = HostEnv();
            jobject kept = Resolve(call.Arg(1));
            // The array kind is read before the pop: the entry that carries it
            // is one of the references the pop releases, and the copy made below
            // belongs to the new entry.
            char kind = 0;
            {
                const std::lock_guard lock(refs_mutex);
                std::uint32_t source = 0;
                if (IndexLocked(call.Arg(1), &source)) {
                    kind = refs[source - 1].mirror_kind;
                }
            }
            if (g_local_frames.empty()) {
                call.Return(call.Arg(1));
                return;
            }
            // The entry that owns `kept` is one of the references the pop is
            // about to release, and a deleted reference cannot be referenced
            // again: the object has to be kept while the frame is still up.
            jobject strong = kept == nullptr ? nullptr : env->NewGlobalRef(kept);
            ReleaseLocalFrame(g_local_frames.size() - 1);
            if (strong == nullptr) {
                call.Return(0);
                return;
            }
            const std::lock_guard lock(refs_mutex);
            const std::uint32_t handle = InsertRef(strong, false);
            if (kind != 0) {
                CreateMirrorLocked(env, handle, kind);
            }
            TrackLocal(handle);
            call.Return(VisibleLocked(handle));
        });

        add(JNI_IDX(NewStringUTF), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            std::string text = ArgString(call, call.Arg(1));
            // A path crosses here from the guest's native half to its Java half,
            // and Java opens it with the framework's own file classes, where no
            // syscall of this kernel can translate it: `new URL(<path>)` and the
            // FileInputStream below it see the raw string. Mapping at the
            // boundary keeps both halves on the same file -- a File built through
            // this bridge already carries the container's path, and a path read
            // back from the framework is already real, so nothing is mapped
            // twice (the mapper leaves a path inside the tree alone).
            if (!text.empty() && (text[0] == '/' || text[0] == 'f' || text[0] == 'F')) {
                const std::string mapped = TranslatedText(text);
                if (mapped != text) {
                    if (LogAllowed("jni-file", 64)) {
                        ARMBAT_LOG_INFO("Armbat", "jni: string path %s -> %s", text.c_str(),
                                        mapped.c_str());
                    }
                    text = mapped;
                }
            }
            call.Return(Handle(env, env->NewStringUTF(text.c_str())));
        });

        add(JNI_IDX(GetStringUTFLength), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            call.Return(static_cast<std::uint32_t>(env->GetStringUTFLength(
                static_cast<jstring>(Resolve(call.Arg(1))))));
        });

        add(JNI_IDX(GetStringLength), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            call.Return(
                static_cast<std::uint32_t>(env->GetStringLength(static_cast<jstring>(Resolve(call.Arg(1))))));
        });

        add(JNI_IDX(GetStringUTFChars), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const std::uint32_t handle = call.Arg(1);
            const jstring text = static_cast<jstring>(Resolve(handle));
            if (text == nullptr) {
                // ART answers null and leaves isCopy alone. Unity relies on it:
                // that is how a null string returned by Java stays null in C#.
                ARMBAT_LOG_WARN("Armbat",
                                    "jni: GetStringUTFChars on a null string (handle=%u, at 0x%08x)",
                                    handle, current_env_lr);
                call.Return(0);
                return;
            }
            const char* chars = env->GetStringUTFChars(text, nullptr);
            if (chars == nullptr) {
                call.Return(0);
                return;
            }
            const std::size_t length = std::strlen(chars) + 1;
            const std::uint32_t cell = imports.AllocateData(static_cast<std::uint32_t>(length));
            // Every string the guest reads is this call, so the line is capped
            // rather than printed per call.
            if (LogAllowed("jni-string", 40)) {
                ARMBAT_LOG_INFO("Armbat",
                                    "jni: GetStringUTFChars \"%s\" len=%zu -> 0x%08x", chars,
                                    length, cell);
            }
            if (cell == 0) {
                ARMBAT_LOG_ERROR("Armbat",
                                    "jni: no room for a %zu byte string", length);
            } else {
                std::memcpy(arena.Ptr(cell), chars, length);
            }
            env->ReleaseStringUTFChars(static_cast<jstring>(Resolve(call.Arg(1))), chars);
            WriteIsCopy(call);
            call.Return(cell);
        });
        add(JNI_IDX(ReleaseStringUTFChars), [this](HleCall& call) {
            if (LogAllowed("jni-release-string", 8)) {
                ARMBAT_LOG_INFO("Armbat",
                                    "jni: ReleaseStringUTFChars 0x%08x", call.Arg(2));
            }
            // The pointer GetStringUTFChars handed out is a block of the HLE
            // data area; not returning it leaks the area one string at a time.
            imports.ReleaseData(call.Arg(2));
        });

        // UTF-16 strings work like the UTF-8 ones: the guest gets a block of the
        // data area, NUL terminated, and gives it back.
        add(JNI_IDX(NewString), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jsize length = static_cast<jsize>(call.Arg(2));
            const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(jchar);
            if (length < 0 || (length > 0 && !arena.IsMapped(call.Arg(1), bytes))) {
                call.Return(0);
                return;
            }
            call.Return(Handle(env, env->NewString(
                                       reinterpret_cast<const jchar*>(arena.Ptr(call.Arg(1))),
                                       length)));
        });
        add(JNI_IDX(GetStringChars), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jstring text = static_cast<jstring>(Resolve(call.Arg(1)));
            if (text == nullptr) {
                call.Return(0);
                return;
            }
            const jsize length = env->GetStringLength(text);
            const std::uint32_t block =
                imports.AllocateData(static_cast<std::uint32_t>((length + 1) * sizeof(jchar)));
            if (block == 0) {
                call.Return(0);
                return;
            }
            auto* chars = reinterpret_cast<jchar*>(arena.Ptr(block));
            if (length > 0) {
                env->GetStringRegion(text, 0, length, chars);
            }
            chars[length] = 0;
            if (call.Arg(2) != 0) {
                const std::uint8_t is_copy = 1;
                call.CopyOut(call.Arg(2), &is_copy, 1);
            }
            call.Return(block);
        });
        add(JNI_IDX(ReleaseStringChars), [this](HleCall& call) {
            imports.ReleaseData(call.Arg(2));
        });
        // A critical section buys native code a pointer it promises not to block
        // on. This bridge never hands out a pointer into Java's own string, so the
        // block is a copy either way and the promise costs nothing; isCopy says
        // so, and ReleaseStringCritical is where the block comes back.
        add(JNI_IDX(GetStringCritical), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jstring text = static_cast<jstring>(Resolve(call.Arg(1)));
            if (text == nullptr) {
                call.Return(0);
                return;
            }
            const jsize length = env->GetStringLength(text);
            const std::uint32_t block =
                imports.AllocateData(static_cast<std::uint32_t>((length + 1) * sizeof(jchar)));
            if (block == 0) {
                call.Return(0);
                return;
            }
            auto* chars = reinterpret_cast<jchar*>(arena.Ptr(block));
            if (length > 0) {
                env->GetStringRegion(text, 0, length, chars);
            }
            chars[length] = 0;
            if (call.Arg(2) != 0) {
                const std::uint8_t is_copy = 1;
                call.CopyOut(call.Arg(2), &is_copy, 1);
            }
            call.Return(block);
        });
        add(JNI_IDX(ReleaseStringCritical), [this](HleCall& call) {
            imports.ReleaseData(call.Arg(2));
        });
        add(JNI_IDX(GetStringRegion), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jstring text = static_cast<jstring>(Resolve(call.Arg(1)));
            const jsize start = static_cast<jsize>(call.Arg(2));
            const jsize length = static_cast<jsize>(call.Arg(3));
            const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(jchar);
            if (text == nullptr || start < 0 || length < 0 ||
                (length > 0 && !arena.IsMapped(call.Arg(4), bytes))) {
                return;
            }
            env->GetStringRegion(text, start, length,
                                 reinterpret_cast<jchar*>(arena.Ptr(call.Arg(4))));
        });
        add(JNI_IDX(GetStringUTFRegion), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jstring text = static_cast<jstring>(Resolve(call.Arg(1)));
            const jsize start = static_cast<jsize>(call.Arg(2));
            const jsize length = static_cast<jsize>(call.Arg(3));
            if (text == nullptr || start < 0 || length < 0) {
                return;
            }
            const jsize total = env->GetStringLength(text);
            if (start > total || length > total - start) {
                // The host throws for a region outside the string, and it has
                // already written part of the buffer by then.
                return;
            }
            // `length` counts UTF-16 units while the copy is modified UTF-8, in
            // which one unit takes one, two or three bytes. The whole string's
            // UTF-8 length bounds what this write can need, which is what the
            // destination mapping has to hold.
            const std::uint64_t bytes =
                static_cast<std::uint64_t>(env->GetStringUTFLength(text));
            if (bytes > 0 && !arena.IsMapped(call.Arg(4), bytes)) {
                if (LogAllowed("jni-utfregion-short", 4)) {
                    ARMBAT_LOG_ERROR("Armbat",
                                     "jni: GetStringUTFRegion needs %llu bytes at 0x%08x, the "
                                     "mapping does not hold them",
                                     static_cast<unsigned long long>(bytes), call.Arg(4));
                }
                return;
            }
            env->GetStringUTFRegion(text, start, length,
                                    reinterpret_cast<char*>(arena.Ptr(call.Arg(4))));
        });

        add(JNI_IDX(FromReflectedMethod), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobject reflected = static_cast<jobject>(Resolve(call.Arg(1)));
            if (reflected == nullptr) {
                call.Return(0);
                return;
            }
            const jmethodID method = env->FromReflectedMethod(reflected);
            if (method == nullptr) {
                env->ExceptionClear();
                call.Return(0);
                return;
            }
            std::string name, signature;
            bool is_static = false;
            if (!DescribeMethod(env, reflected, &name, &signature, &is_static)) {
                call.Return(0);
                return;
            }
            call.Return(AddMethod(env, method, name, signature, is_static));
        });

        add(JNI_IDX(ToReflectedMethod), [this](HleCall& call) {
            // Unity's proxy bridge turns a method id back into a java.lang.reflect
            // Method and invokes the target through it; without this it gets null
            // and its proxy answer is null too.
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            const std::uint32_t method_id = call.Arg(2);
            const MethodRef* ref = MethodAt(method_id);
            if (type == nullptr || ref == nullptr || ref->method == nullptr) {
                call.Return(0);
                return;
            }
            const jclass owner = ref->owner.load(std::memory_order_acquire);
            const jclass target = owner != nullptr ? owner : type;
            jobject reflected =
                env->ToReflectedMethod(target, ref->method, ref->is_static ? JNI_TRUE : JNI_FALSE);
            if (reflected == nullptr) {
                env->ExceptionClear();
                call.Return(0);
                return;
            }
            call.Return(Handle(env, reflected));
        });

        add(JNI_IDX(FromReflectedField), [this](HleCall& call) {
            // Unity's managed AndroidJavaObject finds a field through
            // java.lang.reflect (the signature it would pass is the generic
            // object one) and converts the Field here. Answering null leaves
            // every managed read with a zero field id, whose value is null,
            // so the wrapper's constructor throws instead of returning data.
            JNIEnv* env = HostEnv();
            jobject reflected = static_cast<jobject>(Resolve(call.Arg(1)));
            if (reflected == nullptr) {
                call.Return(0);
                return;
            }
            const jfieldID field = env->FromReflectedField(reflected);
            if (field == nullptr) {
                env->ExceptionClear();
                call.Return(0);
                return;
            }
            std::string name, signature;
            bool is_static = false;
            if (!DescribeField(env, reflected, &name, &signature, &is_static)) {
                call.Return(0);
                return;
            }
            const std::uint32_t id = AddField(field, signature, is_static);
            call.Return(id);
        });

        add(JNI_IDX(ToReflectedField), [this](HleCall& call) {
            // The mirror of FromReflectedField: a field id from this table back
            // as the java.lang.reflect.Field object.
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            const std::uint32_t field_id = call.Arg(2);
            const FieldRef* ref = FieldAt(field_id);
            if (type == nullptr || ref == nullptr || ref->field == nullptr) {
                call.Return(0);
                return;
            }
            jobject reflected =
                env->ToReflectedField(type, ref->field, ref->is_static ? JNI_TRUE : JNI_FALSE);
            if (reflected == nullptr) {
                env->ExceptionClear();
                call.Return(0);
                return;
            }
            call.Return(Handle(env, reflected));
        });

        add(JNI_IDX(GetMethodID), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                call.Return(0);
                return;
            }
            const std::string name = ArgString(call, call.Arg(2));
            const std::string signature = ArgString(call, call.Arg(3));
            jmethodID method = env->GetMethodID(type, name.c_str(), signature.c_str());
            if (method == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(AddMethod(env, method, name, signature, false));
        });

        add(JNI_IDX(GetStaticMethodID), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                call.Return(0);
                return;
            }
            const std::string name = ArgString(call, call.Arg(2));
            const std::string signature = ArgString(call, call.Arg(3));
            jclass owner = nullptr;
            jmethodID method = nullptr;
            if (!GuestActivityThreadMethod(type, name, signature, &owner, &method)) {
                method = env->GetStaticMethodID(type, name.c_str(), signature.c_str());
                if (method == nullptr) {
                    call.Return(0);
                    return;
                }
            }
            call.Return(AddMethod(env, method, name, signature, true, owner));
        });

        add(JNI_IDX(GetFieldID), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            const std::string name = ArgString(call, call.Arg(2));
            const std::string signature = ArgString(call, call.Arg(3));
            if (type == nullptr) {
                MissingClass("GetFieldID", name, signature);
                call.Return(0);
                return;
            }
            jfieldID field = env->GetFieldID(type, name.c_str(), signature.c_str());
            if (field == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(AddField(field, signature, false));
        });

        add(JNI_IDX(GetStaticFieldID), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            const std::string name = ArgString(call, call.Arg(2));
            const std::string signature = ArgString(call, call.Arg(3));
            if (type == nullptr) {
                MissingClass("GetStaticFieldID", name, signature);
                call.Return(0);
                return;
            }
            jfieldID field = env->GetStaticFieldID(type, name.c_str(), signature.c_str());
            if (field == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(AddField(field, signature, true));
        });

        add(JNI_IDX(ExceptionCheck), [](HleCall& call) {
            call.Return(HostEnv()->ExceptionCheck() ? 1 : 0);
        });
        add(JNI_IDX(ExceptionOccurred), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            // The one reference that exists while an exception is pending is the
            // exception itself, so Handle() cannot make it the usual way: it
            // refuses a pending state on purpose (CheckJNI aborts when a global
            // reference is created with an exception thrown). Taking the
            // exception out, referencing it, and putting it back gives the guest
            // the reference it asked for and leaves the thread exactly as the
            // device would: still throwing.
            jobject thrown = env->ExceptionOccurred();
            env->ExceptionClear();
            // The reference is thrown again below, so it is not ours to delete
            // here; the explicit delete at the end owns it.
            const std::uint32_t handle = Handle(env, thrown, 0, false);
            if (thrown != nullptr) {
                env->Throw(static_cast<jthrowable>(thrown));
                env->DeleteLocalRef(thrown);
            }
            call.Return(handle);
        });
        add(JNI_IDX(ExceptionDescribe), [](HleCall&) { HostEnv()->ExceptionDescribe(); });
        add(JNI_IDX(ExceptionClear), [](HleCall&) { HostEnv()->ExceptionClear(); });
        add(JNI_IDX(Throw), [this](HleCall& call) {
            jobject exception = Resolve(call.Arg(1));
            if (exception == nullptr) {
                // "Throw nothing" is not a throw. ART treats a null throwable as
                // a fatal JNI misuse and aborts the process, which for a
                // container means the whole app dies with the guest's mistake.
                ARMBAT_LOG_WARN("Armbat",
                                    "jni: Throw of a null throwable ignored at 0x%08x",
                                    current_env_lr);
                call.Return(0);
                return;
            }
            call.Return(static_cast<std::uint32_t>(
                HostEnv()->Throw(static_cast<jthrowable>(exception))));
        });
        add(JNI_IDX(ThrowNew), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                ARMBAT_LOG_WARN("Armbat",
                                    "jni: ThrowNew of a null class ignored at 0x%08x",
                                    current_env_lr);
                call.Return(0);
                return;
            }
            call.Return(static_cast<std::uint32_t>(
                env->ThrowNew(type, ArgString(call, call.Arg(2)).c_str())));
        });

        add(JNI_IDX(GetJavaVM), [this](HleCall& call) {
            const std::uint32_t value = vm_pointer;
            call.CopyOut(call.Arg(1), &value, sizeof(value));
            call.Return(0);
        });

        add(JNI_IDX(MonitorEnter), [this](HleCall& call) {
            call.Return(static_cast<std::uint32_t>(HostEnv()->MonitorEnter(Resolve(call.Arg(1)))));
        });
        add(JNI_IDX(MonitorExit), [this](HleCall& call) {
            call.Return(static_cast<std::uint32_t>(HostEnv()->MonitorExit(Resolve(call.Arg(1)))));
        });

        add(JNI_IDX(GetArrayLength), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jarray array = static_cast<jarray>(Resolve(call.Arg(1)));
            if (array == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(static_cast<std::uint32_t>(env->GetArrayLength(array)));
        });

        AddArrayType<jboolean>(add, JNI_IDX(GetBooleanArrayElements),
                               JNI_IDX(ReleaseBooleanArrayElements),
                               JNI_IDX(GetBooleanArrayRegion), JNI_IDX(SetBooleanArrayRegion),
                               JNI_IDX(NewBooleanArray));
        AddArrayType<jbyte>(add, JNI_IDX(GetByteArrayElements), JNI_IDX(ReleaseByteArrayElements),
                            JNI_IDX(GetByteArrayRegion), JNI_IDX(SetByteArrayRegion),
                            JNI_IDX(NewByteArray));
        AddArrayType<jchar>(add, JNI_IDX(GetCharArrayElements), JNI_IDX(ReleaseCharArrayElements),
                            JNI_IDX(GetCharArrayRegion), JNI_IDX(SetCharArrayRegion),
                            JNI_IDX(NewCharArray));
        AddArrayType<jshort>(add, JNI_IDX(GetShortArrayElements), JNI_IDX(ReleaseShortArrayElements),
                             JNI_IDX(GetShortArrayRegion), JNI_IDX(SetShortArrayRegion),
                             JNI_IDX(NewShortArray));
        AddArrayType<jint>(add, JNI_IDX(GetIntArrayElements), JNI_IDX(ReleaseIntArrayElements),
                           JNI_IDX(GetIntArrayRegion), JNI_IDX(SetIntArrayRegion),
                           JNI_IDX(NewIntArray));
        AddArrayType<jlong>(add, JNI_IDX(GetLongArrayElements), JNI_IDX(ReleaseLongArrayElements),
                            JNI_IDX(GetLongArrayRegion), JNI_IDX(SetLongArrayRegion),
                            JNI_IDX(NewLongArray));
        AddArrayType<jfloat>(add, JNI_IDX(GetFloatArrayElements), JNI_IDX(ReleaseFloatArrayElements),
                             JNI_IDX(GetFloatArrayRegion), JNI_IDX(SetFloatArrayRegion),
                             JNI_IDX(NewFloatArray));
        AddArrayType<jdouble>(add, JNI_IDX(GetDoubleArrayElements),
                              JNI_IDX(ReleaseDoubleArrayElements), JNI_IDX(GetDoubleArrayRegion),
                              JNI_IDX(SetDoubleArrayRegion), JNI_IDX(NewDoubleArray));

        // GetPrimitiveArrayCritical is the path native code takes for per-frame
        // data: Unity copies the pointer-id and coordinate arrays through it on
        // every touch, and writing into the null it was answered with is a
        // fault. A guest block cannot alias a host array, so this is the
        // copying form, which the specification allows as long as isCopy says
        // so; the block goes back into the array on release.
        add(JNI_IDX(GetPrimitiveArrayCritical), [this](HleCall& call) {
            switch (ArrayKindOf(HostEnv(), Resolve(call.Arg(1)))) {
                case ArrayKind::kBoolean: ArrayElements<jboolean>(call); return;
                case ArrayKind::kByte: ArrayElements<jbyte>(call); return;
                case ArrayKind::kChar: ArrayElements<jchar>(call); return;
                case ArrayKind::kShort: ArrayElements<jshort>(call); return;
                case ArrayKind::kInt: ArrayElements<jint>(call); return;
                case ArrayKind::kLong: ArrayElements<jlong>(call); return;
                case ArrayKind::kFloat: ArrayElements<jfloat>(call); return;
                case ArrayKind::kDouble: ArrayElements<jdouble>(call); return;
                case ArrayKind::kNone: call.Return(0); return;
            }
            call.Return(0);
        });
        add(JNI_IDX(ReleasePrimitiveArrayCritical), [this](HleCall& call) {
            switch (ArrayKindOf(HostEnv(), Resolve(call.Arg(1)))) {
                case ArrayKind::kBoolean: ReleaseArrayElements<jboolean>(call); return;
                case ArrayKind::kByte: ReleaseArrayElements<jbyte>(call); return;
                case ArrayKind::kChar: ReleaseArrayElements<jchar>(call); return;
                case ArrayKind::kShort: ReleaseArrayElements<jshort>(call); return;
                case ArrayKind::kInt: ReleaseArrayElements<jint>(call); return;
                case ArrayKind::kLong: ReleaseArrayElements<jlong>(call); return;
                case ArrayKind::kFloat: ReleaseArrayElements<jfloat>(call); return;
                case ArrayKind::kDouble: ReleaseArrayElements<jdouble>(call); return;
                case ArrayKind::kNone: return;
            }
        });

        add(JNI_IDX(NewObjectArray), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jsize length = static_cast<jsize>(call.Arg(1));
            const std::size_t bytes =
                length > 0 ? static_cast<std::size_t>(length) * sizeof(void*) + 16 : 0;
            const jclass element = static_cast<jclass>(Resolve(call.Arg(2)));
            const jobject array = env->NewObjectArray(length, element, Resolve(call.Arg(3)));
            call.Return(Handle(env, array, bytes));
        });

        add(JNI_IDX(AllocObject), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(Handle(env, env->AllocObject(type)));
        });

        // Direct buffers are the guest's own memory seen through a Java object,
        // so the address handed to the guest is its arena offset, not the host
        // pointer the JVM stores.
        add(JNI_IDX(NewDirectByteBuffer), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const std::uint32_t address = call.Arg(1);
            const std::uint64_t capacity = static_cast<std::uint64_t>(call.Arg(2));
            if (capacity != 0 && !arena.IsMapped(address, capacity)) {
                ARMBAT_LOG_ERROR("Armbat", "jni: direct buffer 0x%08x %llu bytes is not mapped",
                                 address, static_cast<unsigned long long>(capacity));
                call.Return(0);
                return;
            }
            static std::atomic<int> big{0};
            if (capacity >= 65536 && big.fetch_add(1, std::memory_order_relaxed) < 8) {
                ARMBAT_LOG_INFO("Armbat", "jni: guest direct buffer 0x%08x %llu bytes", address,
                                static_cast<unsigned long long>(capacity));
            }
            call.Return(Handle(env, env->NewDirectByteBuffer(arena.Ptr(address),
                                                             static_cast<jlong>(capacity))));
        });
        add(JNI_IDX(GetDirectBufferAddress), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jobject buffer = Resolve(call.Arg(1));
            call.Return(buffer == nullptr ? 0 : DirectBufferAddress(env, buffer));
        });
        add(JNI_IDX(GetDirectBufferCapacity), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            const jobject buffer = Resolve(call.Arg(1));
            const jlong capacity =
                buffer == nullptr ? -1 : env->GetDirectBufferCapacity(buffer);
            call.ReturnPair(static_cast<std::uint32_t>(static_cast<std::uint64_t>(capacity)),
                            static_cast<std::uint32_t>(static_cast<std::uint64_t>(capacity) >> 32));
        });
        add(JNI_IDX(GetObjectArrayElement), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobjectArray array = static_cast<jobjectArray>(Resolve(call.Arg(1)));
            if (array == nullptr) {
                call.Return(0);
                return;
            }
            call.Return(Handle(env, env->GetObjectArrayElement(array,
                                                               static_cast<jsize>(call.Arg(2)))));
        });
        add(JNI_IDX(SetObjectArrayElement), [this](HleCall& call) {
            JNIEnv* env = HostEnv();
            jobjectArray array = static_cast<jobjectArray>(Resolve(call.Arg(1)));
            if (array == nullptr) {
                return;
            }
            FlushMirror(call.Arg(3));
            env->SetObjectArrayElement(array, static_cast<jsize>(call.Arg(2)),
                                       Resolve(call.Arg(3)));
        });

        add(JNI_IDX(RegisterNatives), [this](HleCall& call) {
            call.Return(RegisterGuestNatives(call));
        });
        add(JNI_IDX(UnregisterNatives), [this](HleCall& call) {
            jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
            if (type == nullptr) {
                call.Return(static_cast<std::uint32_t>(JNI_ERR));
                return;
            }
            call.Return(static_cast<std::uint32_t>(HostEnv()->UnregisterNatives(type)));
        });

        add(JNI_IDX(NewObject), [this](HleCall& call) { NewObjectThrough(call, 0); });
        add(JNI_IDX(NewObjectV), [this](HleCall& call) { NewObjectThrough(call, 1); });
        add(JNI_IDX(NewObjectA), [this](HleCall& call) { NewObjectThrough(call, 2); });

        for (int kind = 0; kind < 9; ++kind) {
            add(95 + kind, [this](HleCall& call) { FieldThrough(call, false, false); });
            add(104 + kind, [this](HleCall& call) { FieldThrough(call, false, true); });
            add(145 + kind, [this](HleCall& call) { FieldThrough(call, true, false); });
            add(154 + kind, [this](HleCall& call) { FieldThrough(call, true, true); });
        }

        // Every Call<Type>Method entry point, in the three shapes JNI defines
        // for it: plain, V (va_list) and A (jvalue array).
        constexpr char kResultTypes[10] = {'L', 'Z', 'B', 'C', 'S', 'I', 'J', 'F', 'D', 'V'};
        for (int type = 0; type < 10; ++type) {
            for (int form = 0; form < 3; ++form) {
                const char result = kResultTypes[type];
                add(34 + 3 * type + form, [this, result, form](HleCall& call) {
                    CallThrough(call, result, form, 0);
                });
                add(64 + 3 * type + form, [this, result, form](HleCall& call) {
                    CallThrough(call, result, form, 1);
                });
                add(114 + 3 * type + form, [this, result, form](HleCall& call) {
                    CallThrough(call, result, form, 2);
                });
            }
        }

        add_vm(JNI_VM_IDX(AttachCurrentThread), [this](HleCall& call) {
            const std::uint32_t value = env_pointer;
            call.CopyOut(call.Arg(1), &value, sizeof(value));
            call.Return(0);  // JNI_OK
        });
        add_vm(JNI_VM_IDX(AttachCurrentThreadAsDaemon), [this](HleCall& call) {
            const std::uint32_t value = env_pointer;
            call.CopyOut(call.Arg(1), &value, sizeof(value));
            call.Return(0);
        });
        add_vm(JNI_VM_IDX(DetachCurrentThread), [](HleCall& call) { call.Return(0); });
        add_vm(JNI_VM_IDX(GetEnv), [this](HleCall& call) {
            const std::uint32_t value = env_pointer;
            call.CopyOut(call.Arg(1), &value, sizeof(value));
            call.Return(0);
        });
        add_vm(JNI_VM_IDX(DestroyJavaVM), [](HleCall& call) { call.Return(0); });

        // The runtime image, reached by name: a native library that opens
        // libart.so (or libdvm.so on a Dalvik image) asks for the VM the same
        // way a framework component would, and gets the guest's own VM -- the
        // one its JNI_OnLoad was handed. A library that only needs to know that
        // the process has a Java runtime gets a truthful answer, and everything
        // it then does with the VM lands in the tables above.
        imports.Add("JNI_GetCreatedJavaVMs", [this](HleCall& call) {
            const std::uint32_t buffer = call.Arg(0);
            const std::int32_t capacity = static_cast<std::int32_t>(call.Arg(1));
            const std::uint32_t count_pointer = call.Arg(2);
            const std::uint32_t one = 1;
            const std::uint32_t vm = vm_pointer;
            if (count_pointer == 0 || !call.CopyOut(count_pointer, &one, sizeof(one))) {
                call.Return(static_cast<std::uint32_t>(JNI_EINVAL));
                return;
            }
            if (capacity > 0 && buffer != 0 && !call.CopyOut(buffer, &vm, sizeof(vm))) {
                call.Return(static_cast<std::uint32_t>(JNI_EINVAL));
                return;
            }
            call.Return(static_cast<std::uint32_t>(JNI_OK));
        });
        imports.Add("JNI_CreateJavaVM", [](HleCall& call) {
            // The library is running inside a process that already has a VM;
            // a device refuses a second one and so does the container.
            call.Return(static_cast<std::uint32_t>(JNI_EEXIST));
        });
        imports.Add("JNI_GetDefaultJavaVMInitArgs", [](HleCall& call) {
            std::int32_t version = 0;
            if (!call.CopyIn(call.Arg(0), &version, sizeof(version))) {
                call.Return(static_cast<std::uint32_t>(JNI_EINVAL));
                return;
            }
            const bool known = version == JNI_VERSION_1_2 || version == JNI_VERSION_1_4 ||
                               version == JNI_VERSION_1_6;
            call.Return(static_cast<std::uint32_t>(known ? JNI_OK : JNI_EVERSION));
        });
    }

    // The entry a guest handle names, or null when no such handle was ever
    // published. Reading the slot is what makes the table safe to grow while
    // other threads are calling into it.
    MethodRef* MethodAt(std::uint32_t id) const {
        if (id == 0 || id > method_count.load(std::memory_order_acquire)) {
            return nullptr;
        }
        return method_slots[id - 1].load(std::memory_order_acquire);
    }

    FieldRef* FieldAt(std::uint32_t id) const {
        if (id == 0 || id > field_count.load(std::memory_order_acquire)) {
            return nullptr;
        }
        return field_slots[id - 1].load(std::memory_order_acquire);
    }

    std::uint32_t AddMethod(JNIEnv* env, jmethodID method, const std::string& name,
                            const std::string& signature, bool is_static,
                            jclass owner = nullptr) {
        // The host method id is not usable from the guest, so the table position
        // is what the guest gets back.
        (void)env;
        const std::lock_guard lock(refs_mutex);
        if (const auto found = method_ids.find(method); found != method_ids.end()) {
            if (owner != nullptr) {
                MethodRef* existing =
                    method_slots[found->second - 1].load(std::memory_order_acquire);
                if (existing != nullptr) {
                    jclass expected = nullptr;
                    existing->owner.compare_exchange_strong(
                        expected, owner, std::memory_order_acq_rel, std::memory_order_acquire);
                }
            }
            return found->second;
        }
        const std::uint32_t count = method_count.load(std::memory_order_relaxed);
        if (count >= kMaxMethods) {
            static std::atomic<int> reported{0};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 4) {
                ARMBAT_LOG_ERROR("Armbat", "jni: method table is full, %s%s is not callable",
                                 name.c_str(), signature.c_str());
            }
            return 0;
        }
        method_slots[count].store(new MethodRef{method, name, signature, is_static, owner},
                                  std::memory_order_relaxed);
        method_ids.emplace(method, count + 1);
        // The count is the publication: an id the guest already holds names a
        // finished entry even while the next one is being written.
        method_count.store(count + 1, std::memory_order_release);
        return count + 1;
    }

    std::uint32_t AddField(jfieldID field, const std::string& signature, bool is_static) {
        const std::lock_guard lock(refs_mutex);
        const auto key = std::make_tuple(field, signature, is_static);
        if (const auto found = field_ids.find(key); found != field_ids.end()) {
            return found->second;
        }
        const std::uint32_t count = field_count.load(std::memory_order_relaxed);
        if (count >= kMaxFields) {
            return 0;
        }
        field_slots[count].store(new FieldRef{field, signature, is_static},
                                 std::memory_order_relaxed);
        field_ids.emplace(key, count + 1);
        field_count.store(count + 1, std::memory_order_release);
        return count + 1;
    }

    // JNI descriptor of a Class object. The reflected name of a primitive is its
    // own keyword, an array keeps the '[' prefix it already carries, and every
    // other name is an object type with dots turned into slashes.
    std::string ClassDescriptor(JNIEnv* env, jclass type) {
        if (type == nullptr) {
            return std::string();
        }
        jclass class_class = env->FindClass("java/lang/Class");
        const jmethodID get_name = env->GetMethodID(class_class, "getName", "()Ljava/lang/String;");
        std::string name;
        auto text = static_cast<jstring>(env->CallObjectMethod(type, get_name));
        if (text != nullptr) {
            const char* chars = env->GetStringUTFChars(text, nullptr);
            if (chars != nullptr) {
                name = chars;
                env->ReleaseStringUTFChars(text, chars);
            }
            env->DeleteLocalRef(text);
        }
        env->DeleteLocalRef(class_class);
        static const std::pair<const char*, char> primitives[] = {
            {"void", 'V'},   {"boolean", 'Z'}, {"byte", 'B'},  {"char", 'C'},
            {"short", 'S'},  {"int", 'I'},     {"long", 'J'},  {"float", 'F'},
            {"double", 'D'},
        };
        for (const auto& [keyword, letter] : primitives) {
            if (name == keyword) {
                return std::string(1, letter);
            }
        }
        for (char& character : name) {
            if (character == '.') {
                character = '/';
            }
        }
        if (!name.empty() && name[0] == '[') {
            return name;
        }
        return "L" + name + ";";
    }

    // Name, JNI descriptor and kind of a reflected java.lang.reflect.Field.
    // FromReflectedField has to answer with the same table entry GetFieldID
    // would have produced: the field read handlers pick the marshalling by the
    // descriptor, and a field found through reflection carries only its type.
    bool DescribeField(JNIEnv* env, jobject field, std::string* name, std::string* signature,
                       bool* is_static) {
        jclass field_class = env->FindClass("java/lang/reflect/Field");
        bool done = false;
        if (field_class != nullptr) {
            const jmethodID get_name =
                env->GetMethodID(field_class, "getName", "()Ljava/lang/String;");
            const jmethodID get_type =
                env->GetMethodID(field_class, "getType", "()Ljava/lang/Class;");
            const jmethodID get_modifiers = env->GetMethodID(field_class, "getModifiers", "()I");
            if (get_name != nullptr && get_type != nullptr && get_modifiers != nullptr) {
                auto text = static_cast<jstring>(env->CallObjectMethod(field, get_name));
                if (text != nullptr) {
                    const char* chars = env->GetStringUTFChars(text, nullptr);
                    if (chars != nullptr) {
                        *name = chars;
                        env->ReleaseStringUTFChars(text, chars);
                    }
                    env->DeleteLocalRef(text);
                }
                auto type = static_cast<jclass>(env->CallObjectMethod(field, get_type));
                *signature = ClassDescriptor(env, type);
                if (type != nullptr) {
                    env->DeleteLocalRef(type);
                }
                const jint modifiers = env->CallIntMethod(field, get_modifiers);
                // java.lang.reflect.Modifier.STATIC
                *is_static = (modifiers & 0x0008) != 0;
                done = !name->empty() && !signature->empty();
            }
            env->DeleteLocalRef(field_class);
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return false;
        }
        return done;
    }

    // Name, JNI descriptor and kind of a reflected java.lang.reflect.Method.
    // FromReflectedMethod has to answer with the same table entry GetMethodID
    // would have produced, so the whole signature is rebuilt from the types the
    // Method carries: the call handlers marshal arguments by it.
    //
    // The reflected object may also be a Constructor -- FromReflectedMethod
    // accepts both, and asking a Constructor for getName aborts the process
    // under CheckJNI. A constructor is described the way GetMethodID("<init>")
    // would describe it, so NewObjectA finds it in the same table.
    bool DescribeMethod(JNIEnv* env, jobject method, std::string* name, std::string* signature,
                        bool* is_static) {
        jclass method_class = env->FindClass("java/lang/reflect/Method");
        jclass constructor_class = env->FindClass("java/lang/reflect/Constructor");
        bool done = false;
        if (method_class != nullptr && constructor_class != nullptr) {
            const bool is_constructor = env->IsInstanceOf(method, constructor_class) == JNI_TRUE;
            const jclass type_class =
                env->FindClass(is_constructor ? "java/lang/reflect/Constructor"
                                              : "java/lang/reflect/Method");
            const jmethodID get_name =
                is_constructor
                    ? nullptr
                    : env->GetMethodID(type_class, "getName", "()Ljava/lang/String;");
            const jmethodID get_return =
                is_constructor
                    ? nullptr
                    : env->GetMethodID(type_class, "getReturnType", "()Ljava/lang/Class;");
            const jmethodID get_params =
                env->GetMethodID(type_class, "getParameterTypes", "()[Ljava/lang/Class;");
            const jmethodID get_modifiers =
                env->GetMethodID(type_class, "getModifiers", "()I");
            if (get_params != nullptr && get_modifiers != nullptr &&
                (is_constructor || (get_name != nullptr && get_return != nullptr))) {
                if (is_constructor) {
                    *name = "<init>";
                } else {
                    auto text = static_cast<jstring>(env->CallObjectMethod(method, get_name));
                    if (text != nullptr) {
                        const char* chars = env->GetStringUTFChars(text, nullptr);
                        if (chars != nullptr) {
                            *name = chars;
                            env->ReleaseStringUTFChars(text, chars);
                        }
                        env->DeleteLocalRef(text);
                    }
                }
                std::string descriptor = "(";
                auto params = static_cast<jobjectArray>(env->CallObjectMethod(method, get_params));
                if (params != nullptr) {
                    const jsize count = env->GetArrayLength(params);
                    for (jsize i = 0; i < count; ++i) {
                        auto parameter = static_cast<jclass>(env->GetObjectArrayElement(params, i));
                        descriptor += ClassDescriptor(env, parameter);
                        if (parameter != nullptr) {
                            env->DeleteLocalRef(parameter);
                        }
                    }
                    env->DeleteLocalRef(params);
                }
                descriptor += ')';
                if (is_constructor) {
                    descriptor += 'V';
                } else {
                    auto returned = static_cast<jclass>(env->CallObjectMethod(method, get_return));
                    descriptor += ClassDescriptor(env, returned);
                    if (returned != nullptr) {
                        env->DeleteLocalRef(returned);
                    }
                }
                *signature = std::move(descriptor);
                const jint modifiers = env->CallIntMethod(method, get_modifiers);
                // java.lang.reflect.Modifier.STATIC
                *is_static = !is_constructor && (modifiers & 0x0008) != 0;
                done = !name->empty();
            }
            if (type_class != nullptr) {
                env->DeleteLocalRef(type_class);
            }
        }
        if (method_class != nullptr) {
            env->DeleteLocalRef(method_class);
        }
        if (constructor_class != nullptr) {
            env->DeleteLocalRef(constructor_class);
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return false;
        }
        return done;
    }

    // ---- arrays -----------------------------------------------------------

    enum class ArrayKind {
        kBoolean,
        kByte,
        kChar,
        kShort,
        kInt,
        kLong,
        kFloat,
        kDouble,
        kNone
    };

    // The element type of a primitive array. A critical section may not call
    // back into the framework, and the guest may hand back any array, so the type
    // is read from the array's own class name ("[I", "[F", ...). Resolving the
    // array classes by FindClass would depend on which class loader the calling
    // thread happens to see, and a wrong answer here is a null block the guest
    // writes into.
    ArrayKind ArrayKindOf(JNIEnv* env, jobject object) {
        if (object == nullptr) {
            if (LogAllowed("jni-array-null", 4)) {
                ARMBAT_LOG_ERROR("Armbat", "jni: %s got a null array",
                                    EnvName(current_env_index));
            }
            return ArrayKind::kNone;
        }
        jclass array_class = env->GetObjectClass(object);
        if (array_class == nullptr) {
            env->ExceptionClear();
            return ArrayKind::kNone;
        }
        jclass class_class = env->GetObjectClass(array_class);
        jmethodID get_name =
            class_class != nullptr ? env->GetMethodID(class_class, "getName", "()Ljava/lang/String;")
                                   : nullptr;
        std::string name;
        if (get_name != nullptr) {
            auto text = static_cast<jstring>(env->CallObjectMethod(array_class, get_name));
            if (text != nullptr) {
                const char* utf = env->GetStringUTFChars(text, nullptr);
                if (utf != nullptr) {
                    name = utf;
                    env->ReleaseStringUTFChars(text, utf);
                }
                env->DeleteLocalRef(text);
            }
        }
        env->DeleteLocalRef(array_class);
        if (class_class != nullptr) {
            env->DeleteLocalRef(class_class);
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return ArrayKind::kNone;
        }
        if (name.size() == 2 && name[0] == '[') {
            switch (name[1]) {
                case 'Z': return ArrayKind::kBoolean;
                case 'B': return ArrayKind::kByte;
                case 'C': return ArrayKind::kChar;
                case 'S': return ArrayKind::kShort;
                case 'I': return ArrayKind::kInt;
                case 'J': return ArrayKind::kLong;
                case 'F': return ArrayKind::kFloat;
                case 'D': return ArrayKind::kDouble;
                default: break;
            }
        }
        if (LogAllowed("jni-array-kind", 4)) {
            ARMBAT_LOG_ERROR("Armbat", "jni: cannot tell the element type of %s",
                                name.empty() ? "an object that is not an array" : name.c_str());
        }
        return ArrayKind::kNone;
    }

    template <typename T>
    static void RefreshElements(JNIEnv* env, jobject array, jsize length, void* target) {
        HostGetArrayRegion<T>(env, static_cast<jarray>(array), 0, length,
                              static_cast<T*>(target));
    }

    template <typename T>
    void TrackAlias(JNIEnv* env, jarray array, std::uint32_t block, jsize length,
                    std::uint64_t bytes) {
        jobject global = env->NewGlobalRef(array);
        if (global == nullptr) {
            return;
        }
        jobject evicted = nullptr;
        {
            const std::lock_guard lock(alias_mutex);
            if (aliases.size() >= kAliasCount) {
                evicted = aliases.front().array;
                aliases.erase(aliases.begin());
            }
            aliases.push_back(
                ElementsAlias{global, block, length, bytes, &RefreshElements<T>, MirrorThread()});
            alias_count.store(aliases.size(), std::memory_order_release);
            // Freed under the same lock that RefreshAliases pins its copy with: a
            // reference dropped outside it could be released between that copy and
            // the copies back into the blocks.
            if (evicted != nullptr) {
                env->DeleteGlobalRef(evicted);
            }
        }
    }

    void UntrackAlias(std::uint32_t block) {
        const std::lock_guard lock(alias_mutex);
        for (auto it = aliases.begin(); it != aliases.end(); ++it) {
            if (it->block == block) {
                jobject dropped = it->array;
                aliases.erase(it);
                alias_count.store(aliases.size(), std::memory_order_release);
                HostEnv()->DeleteGlobalRef(dropped);
                break;
            }
        }
    }

    // Called after every Java method returns: whatever the array now holds is what
    // a guest still reading its block has to see. The list is copied out under the
    // lock so the JNI copies below run without it, and it is a fixed array because
    // this sits on the call path.
    void RefreshAliases() {
        if (alias_count.load(std::memory_order_acquire) == 0) {
            return;
        }
        std::array<ElementsAlias, kAliasCount> live{};
        std::size_t count = 0;
        JNIEnv* env = HostEnv();
        if (env == nullptr) {
            return;
        }
        {
            const std::lock_guard lock(alias_mutex);
            count = aliases.size();
            std::copy_n(aliases.begin(), count, live.begin());
            // Pin each entry while the table still owns it. The table is kept
            // short by evicting its oldest entry, and a guest that releases its
            // elements drops one too -- on any thread, at any moment, including
            // between the copy above and the copies below. A global reference
            // that is deleted there leaves a slot the collector has already
            // emptied, and the next GetIntArrayRegion dereferences null inside
            // ART. A local reference made here keeps the array alive for this
            // pass and costs nothing else.
            for (std::size_t i = 0; i < count; ++i) {
                live[i].array = env->NewLocalRef(live[i].array);
            }
        }
        if (count != 0) {
            const std::uintptr_t thread = MirrorThread();
            std::uint64_t budget = kAliasBudget;
            for (std::size_t i = 0; i < count; ++i) {
                const ElementsAlias& alias = live[i];
                if (alias.owner != thread || alias.array == nullptr ||
                    alias.refresh == nullptr || alias.bytes > budget ||
                    !arena.IsMapped(alias.block, alias.bytes)) {
                    continue;
                }
                budget -= alias.bytes;
                alias.refresh(env, alias.array, alias.length, arena.Ptr(alias.block));
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (live[i].array != nullptr) {
                    env->DeleteLocalRef(live[i].array);
                }
            }
        }
    }

    // A guest sees an array as a block of the HLE data area. Elements are
    // copied in on the Get and back on Release unless the guest asks for
    // JNI_ABORT, which is what makes a byte array read from Java usable.
    template <typename T>
    void ArrayElements(HleCall& call) {
        JNIEnv* env = HostEnv();
        jarray array = static_cast<jarray>(Resolve(call.Arg(1)));
        if (array == nullptr) {
            call.Return(0);
            return;
        }
        const jsize length = env->GetArrayLength(array);
        if (length < 0) {
            call.Return(0);
            return;
        }
        const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(T);
        if (bytes > 0x3FFFFFFFu) {
            call.Return(0);
            return;
        }
        const std::uint32_t block =
            imports.AllocateData(bytes == 0 ? 1 : static_cast<std::uint32_t>(bytes));
        if (block == 0) {
            if (LogAllowed("jni-noarray-block", 4)) {
                ARMBAT_LOG_ERROR("Armbat", "jni: no guest block for %d array elements", length);
            }
            call.Return(0);
            return;
        }
        if (length > 0) {
            HostGetArrayRegion<T>(env, array, 0, length,
                                  reinterpret_cast<T*>(arena.Ptr(block)));
            // The guest just read Java's contents into a block of its own, so
            // Java's object is what a later flush must not be overwritten with.
            MarkMirrorClean(call.Arg(1));
        }
        // The pointer is handed out as a copy, so it has to keep following the
        // array: see ElementsAlias.
        if (length > 0) {
            TrackAlias<T>(env, array, block, length, bytes);
        }
        if (call.Arg(2) != 0) {
            const std::uint8_t is_copy = 1;
            call.CopyOut(call.Arg(2), &is_copy, 1);
        }
        call.Return(block);
    }

    template <typename T>
    void ReleaseArrayElements(HleCall& call) {
        JNIEnv* env = HostEnv();
        jarray array = static_cast<jarray>(Resolve(call.Arg(1)));
        const std::uint32_t block = call.Arg(2);
        if (block == 0) {
            return;
        }
        const std::uint32_t mode = call.Arg(3);
        if (mode != JNI_ABORT && array != nullptr) {
            const jsize length = env->GetArrayLength(array);
            const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(T);
            if (length > 0 && arena.IsMapped(block, bytes)) {
                HostSetArrayRegion<T>(env, array, 0, length,
                                      reinterpret_cast<const T*>(arena.Ptr(block)));
                // The guest wrote through the alias block, so Java's copy is
                // ahead of the Dalvik-shaped mirror made earlier.
                MarkMirrorClean(call.Arg(1));
            }
        }
        // JNI_COMMIT asks for the contents and keeps the buffer: the caller goes
        // on using the same pointer and releases it again later. Returning the
        // block here hands it to the next AllocateData, so another array's bytes
        // land in this one -- or the caller writes into whatever now owns it.
        UntrackAlias(block);
        if (mode != JNI_COMMIT) {
            imports.ReleaseData(block);
        }
    }

    // A guest block is only safe to hand to a host memcpy up to the end of the
    // pages that are committed writable: since the guest's mprotect is applied to
    // the arena, a page it protected read-only is host-immutable, and a host
    // memcpy into it faults in the middle of an HLE call.
    std::uint32_t MappedSpan(const GuestArena& arena, std::uint32_t block,
                             std::uint64_t bytes) {
        if (bytes == 0) {
            return 0;
        }
        // Bounded by `bytes`: the run past it is never used, and it is the
        // guest's whole heap long when the array sits in the middle of it.
        const std::uint64_t end =
            arena.AccessibleEnd(block, static_cast<std::uint64_t>(block) + bytes);
        const std::uint64_t room = end > block ? end - block : 0;
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(room, bytes));
    }

    template <typename T>
    void GetArrayRegion(HleCall& call) {
        JNIEnv* env = HostEnv();
        jarray array = static_cast<jarray>(Resolve(call.Arg(1)));
        const jsize start = static_cast<jsize>(call.Arg(2));
        const jsize length = static_cast<jsize>(call.Arg(3));
        const std::uint32_t block = call.Arg(4);
        const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(T);
        if (array == nullptr || start < 0 || length < 0 || block == 0 || length == 0) {
            // A skipped copy leaves the caller's buffer untouched, so a
            // destination or a length that cannot be served turns into a body
            // the guest parses as garbage with nothing in the log to say why.
            if (array != nullptr && LogAllowed("jni-region-empty", 16)) {
                ARMBAT_LOG_WARN("Armbat",
                                "jni: region skipped dest=0x%08x start=%d len=%d handle=%u",
                                block, static_cast<int>(start), static_cast<int>(length),
                                call.Arg(1));
            }
            return;
        }
        const jsize elements = static_cast<jsize>(MappedSpan(arena, block, bytes) / sizeof(T));
        if (elements < length && LogAllowed("jni-region-short", 8)) {
            ARMBAT_LOG_ERROR("Armbat",
                             "jni: GetArrayRegion of %d elements, %d fit the mapping", length,
                             elements);
        }
        if (elements > 0) {
            HostGetArrayRegion<T>(env, array, start, elements,
                                  reinterpret_cast<T*>(arena.Ptr(block)));
            // Java's contents are now in the caller's buffer; the copy the
            // guest may still hold is older and must not be flushed back.
            MarkMirrorClean(call.Arg(1));
            if (env->ExceptionCheck() && LogAllowed("jni-region-threw", 8)) {
                ARMBAT_LOG_ERROR("Armbat", "jni: GetArrayRegion of %d elements threw", length);
            }
        }
    }

    template <typename T>
    void SetArrayRegion(HleCall& call) {
        JNIEnv* env = HostEnv();
        jarray array = static_cast<jarray>(Resolve(call.Arg(1)));
        const jsize start = static_cast<jsize>(call.Arg(2));
        const jsize length = static_cast<jsize>(call.Arg(3));
        const std::uint32_t block = call.Arg(4);
        const std::uint64_t bytes = static_cast<std::uint64_t>(length) * sizeof(T);
        if (array == nullptr || start < 0 || length < 0 || block == 0 || length == 0) {
            return;
        }
        const jsize elements = static_cast<jsize>(MappedSpan(arena, block, bytes) / sizeof(T));
        if (elements < length && LogAllowed("jni-setregion-short", 8)) {
            ARMBAT_LOG_ERROR("Armbat",
                             "jni: SetArrayRegion of %d elements, %d fit the mapping", length,
                             elements);
        }
        if (elements > 0) {
            HostSetArrayRegion<T>(env, array, start, elements,
                                  reinterpret_cast<const T*>(arena.Ptr(block)));
            // Java's copy is now the newer one: a flush of the guest-side copy
            // would undo exactly this write.
            MarkMirrorClean(call.Arg(1));
        }
    }

    template <typename T>
    void NewArray(HleCall& call) {
        JNIEnv* env = HostEnv();
        const jsize length = static_cast<jsize>(call.Arg(1));
        const std::size_t bytes =
            length > 0 ? static_cast<std::size_t>(length) * sizeof(T) + 16 : 0;
        call.Return(Handle(env, HostNewArray<T>(env, length), bytes, true, ElementKindOf<T>()));
    }

    template <typename T, typename Add>
    void AddArrayType(Add& add, std::size_t elements, std::size_t release, std::size_t get_region,
                      std::size_t set_region, std::size_t create) {
        add(elements, [this](HleCall& call) { ArrayElements<T>(call); });
        add(release, [this](HleCall& call) { ReleaseArrayElements<T>(call); });
        add(get_region, [this](HleCall& call) { GetArrayRegion<T>(call); });
        add(set_region, [this](HleCall& call) { SetArrayRegion<T>(call); });
        add(create, [this](HleCall& call) { NewArray<T>(call); });
    }

    // A null class reaches the id lookups when the guest stores the answer of a
    // FindClass that failed, or keeps a local reference past the call that made
    // it. CheckJNI aborts the whole process for one, and a lookup that cannot
    // name its class answers zero on the platform as well, so it is answered
    // here and named once -- the alternative is a crash report that says
    // nothing about which class the archive lost.
    void MissingClass(const char* entry, const std::string& name,
                      const std::string& signature) {
        static std::mutex mutex;
        static std::set<std::string> logged;
        const std::lock_guard lock(mutex);
        if (logged.size() >= 100 ||
            !logged.insert(std::string(entry) + " " + name + signature).second) {
            return;
        }
        ARMBAT_LOG_INFO("Armbat", "jni: %s on a null class: %s%s", entry, name.c_str(),
                            signature.c_str());
    }

    // Names the guest may ask for that the process must answer with its own
    // class. Kept in one place so a lookup by JNI, by descriptor and by Java
    // reflection all land on the same implementation.
    std::string GuestClassName(const std::string& name) {
        // Descriptors arrive from the registration pass, binary names from
        // FindClass; both spell the same class.
        if (name == "dalvik/system/DexClassLoader" || name == "Ldalvik/system/DexClassLoader;") {
            return name.front() == 'L' ? "Ldev/armbat/GuestDexClassLoader;"
                                       : "dev/armbat/GuestDexClassLoader";
        }
        return name;
    }

    // The class loader that defines the guest's classes, asked for one by the
    // name the guest used. ClassLoader.loadClass cannot resolve array
    // descriptors ([B, [Ljava/lang/String;), while Class.forName can, and it
    // takes the dotted binary name that BinaryName produces.
    //
    // `initialize` is false for the registration pass: it asks for a class only
    // to bind its Java_* entry points, and running <clinit> there would call a
    // native method that pass has not bound yet. The failed initializer leaves
    // the class erroneous for good -- FIFA 14's com.ea.blast.MouseAndroid calls
    // its own NativeGetIdRawMouseDown from <clinit>, so every later use of the
    // class reports NoClassDefFoundError.
    jclass GuestClass(const std::string& name, bool initialize = true) {
        JNIEnv* env = HostEnv();
        if (env == nullptr || loader == nullptr) {
            return nullptr;
        }
        // A DEX an archive downloaded into its own cache is writable, and the
        // framework refuses to open one (Android 14 and later). The container's
        // subclass stages the bytes read-only first; the dex rewrite points the
        // archive's own bytecode at it, but a native caller asks for the class
        // by name through JNI and never runs that rewrite, so the same
        // substitution has to happen here. Play Games' GameServicesBuilder was
        // the case that surfaced it: without its jar the SDK answers null for
        // every service object, and the archive's plugin layer then fails on a
        // null in its resume path.
        const std::string class_name = GuestClassName(name);
        jclass class_class = env->FindClass("java/lang/Class");
        if (class_class == nullptr) {
            env->ExceptionClear();
            return nullptr;
        }
        const jmethodID for_name = env->GetStaticMethodID(
            class_class, "forName", "(Ljava/lang/String;ZLjava/lang/ClassLoader;)Ljava/lang/Class;");
        if (for_name == nullptr) {
            env->ExceptionClear();
            env->DeleteLocalRef(class_class);
            return nullptr;
        }
        jstring text = env->NewStringUTF(BinaryName(class_name).c_str());
        jobject type = env->CallStaticObjectMethod(class_class, for_name, text,
                                                   initialize ? JNI_TRUE : JNI_FALSE, loader);
        env->DeleteLocalRef(text);
        env->DeleteLocalRef(class_class);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            return nullptr;
        }
        return static_cast<jclass>(type);
    }

    // A native method registered by the library itself (JNI_OnLoad path): the
    // array is a guest JNINativeMethod triple of guest pointers.
    std::uint32_t RegisterGuestNatives(HleCall& call) {
        JNIEnv* env = HostEnv();
        // Registration happens from the guest's JNI_OnLoad, and several guest
        // threads may do it at once: one registration at a time keeps the native
        // table's numbering and the trampoline slots in step.
        const std::lock_guard lock(mutex);
        const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
        const std::uint32_t count = call.Arg(3);
        std::vector<JNINativeMethod> table;
        std::vector<std::string> names;
        std::vector<std::string> signatures;
        table.reserve(count);
        names.reserve(count);
        signatures.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t entry[3] = {};
            if (!call.CopyIn(call.Arg(2) + i * 12, entry, sizeof(entry))) {
                return JNI_ERR;
            }
            names.push_back(ArgString(call, entry[0]));
            signatures.push_back(ArgString(call, entry[1]));
        }
        for (std::uint32_t i = 0; i < count; ++i) {
            std::uint32_t entry[3] = {};
            call.CopyIn(call.Arg(2) + i * 12, entry, sizeof(entry));
            natives.push_back(NativeMethod{entry[2], signatures[i], names[i]});
            const std::uint32_t id = static_cast<std::uint32_t>(natives.size() - 1);
            void* trampoline = MakeTrampoline(id);
            if (trampoline == nullptr) {
                // Out of stubs. A null function pointer in the table is a fault
                // inside the guest's own call, so the method is left unregistered
                // and the log says which one and that the pool is the reason.
                static std::atomic<bool> reported{false};
                if (!reported.exchange(true)) {
                    ARMBAT_LOG_ERROR("Armbat", "jni: trampoline pool exhausted (%zu), dropped %s",
                                     kTrampolineCount, names[i].c_str());
                }
                natives.pop_back();
                continue;
            }
            // The trampoline exists and is executable, so the entry can now be
            // reached: publish it before ART is given the pointer.
            natives_published.store(static_cast<std::uint32_t>(natives.size()),
                                    std::memory_order_release);
            table.push_back(JNINativeMethod{const_cast<char*>(names[i].c_str()),
                                            const_cast<char*>(signatures[i].c_str()), trampoline});
        }
        const jint result = env->RegisterNatives(type, table.data(), static_cast<jint>(table.size()));
        return static_cast<std::uint32_t>(result);
    }

    // ---- trampolines -------------------------------------------------------

    static std::uint32_t StpX(int rt, int rt2, int offset) {
        return 0xA9000000u | (static_cast<std::uint32_t>(offset / 8) << 15) |
               (static_cast<std::uint32_t>(rt2) << 10) | (31u << 5) | static_cast<std::uint32_t>(rt);
    }

    static std::uint32_t StpD(int rt, int rt2, int offset) {
        return 0x6D000000u | (static_cast<std::uint32_t>(offset / 8) << 15) |
               (static_cast<std::uint32_t>(rt2) << 10) | (31u << 5) | static_cast<std::uint32_t>(rt);
    }

    // Writes a dispatcher stub into the next free slot. The slot is made writable
    // for the write and executable immediately after, so no other trampoline is
    // ever non-executable. Returns nullptr when the slots run out.
    void* MakeTrampoline(std::uint32_t id) {
        if (trampolines == nullptr || trampolines_used >= kTrampolineCount) {
            return nullptr;
        }
        auto* slot = trampolines + trampolines_used * kTrampolineStride;
        auto* code = reinterpret_cast<std::uint32_t*>(slot);
        ++trampolines_used;
        if (mprotect(slot, kTrampolineStride, PROT_READ | PROT_WRITE) != 0) {
            ARMBAT_LOG_ERROR("Armbat", "jni: trampoline slot is not writable (%d)", errno);
            return nullptr;
        }

        code[0] = 0xD10243FFu;  // sub sp, sp, #0x90
        code[1] = StpX(0, 1, 0);
        code[2] = StpX(2, 3, 16);
        code[3] = StpX(4, 5, 32);
        code[4] = StpX(6, 7, 48);
        code[5] = StpD(0, 1, 64);
        code[6] = StpD(2, 3, 80);
        code[7] = StpD(4, 5, 96);
        code[8] = StpD(6, 7, 112);
        code[9] = 0x910003E0u;                       // mov x0, sp
        code[10] = 0x910243E1u;                      // add x1, sp, #0x90
        code[11] = 0x52800000u | (id << 5) | 2u;     // movz w2, #id

        // The caller's link register lives in the frame: `blr` overwrites lr with
        // the address of the instructions that follow it, so without saving it
        // first the `ret` at the end would jump back into this same trampoline
        // and spin there forever.
        code[12] = 0xF90043FEu;                      // str x30, [sp, #128]

        // The dispatcher address is materialised, not loaded from a literal: a
        // literal after `blr` would sit on the return address and the trampoline
        // would resume in the middle of it (SIGILL).
        const std::uint64_t dispatcher = reinterpret_cast<std::uint64_t>(&ArmBatNativeDispatch);
        code[13] = 0xD2800000u | (static_cast<std::uint32_t>(dispatcher & 0xFFFFu) << 5) | 16u;
        code[14] = 0xF2800000u | (1u << 21) |
                   (static_cast<std::uint32_t>((dispatcher >> 16) & 0xFFFFu) << 5) | 16u;
        code[15] = 0xF2800000u | (2u << 21) |
                   (static_cast<std::uint32_t>((dispatcher >> 32) & 0xFFFFu) << 5) | 16u;
        code[16] = 0xF2800000u | (3u << 21) |
                   (static_cast<std::uint32_t>((dispatcher >> 48) & 0xFFFFu) << 5) | 16u;
        code[17] = 0xD63F0200u;                      // blr x16
        // The dispatcher answers in x0. JNI returns a float or double in d0, so
        // copy the (possibly 64-bit) result there as well: for ints ART ignores
        // it, for floats the low half is already the softfp bit pattern.
        code[18] = 0x9E670000u;                      // fmov d0, x0
        code[19] = 0xF94043FEu;                      // ldr x30, [sp, #128]
        code[20] = 0x910243FFu;                      // add sp, sp, #0x90
        code[21] = 0xD65F03C0u;                      // ret
        // The guest may call the slot as soon as ART has the address, which is
        // before this function returns to the registration site.
        __builtin___clear_cache(reinterpret_cast<char*>(slot),
                                reinterpret_cast<char*>(slot) + kTrampolineStride);
        if (mprotect(slot, kTrampolineStride, PROT_READ | PROT_EXEC) != 0) {
            ARMBAT_LOG_ERROR("Armbat", "jni: trampoline slot is not executable (%d)", errno);
            return nullptr;
        }
        return slot;
    }

    static std::uint64_t ArmBatNativeDispatch(std::uint64_t* frame, std::uint64_t* stack_args,
                                              std::uint32_t id);
    std::uint64_t Dispatch(std::uint64_t* frame, std::uint64_t* stack_args, std::uint32_t id);

    std::string SilenceLibraries(const std::vector<std::string>& libraries,
                                 const std::vector<std::string>& calls);
    bool AnswersInstead(NativeMethod& method);
    bool SilencedCallName(const std::string& name) const;
    bool SilencedJavaCall(JNIEnv* env, const MethodRef& ref, int family, jobject object,
                          jobject type);

    // ---- guest calls into the framework ------------------------------------

    // ---- arguments and calls ----------------------------------------------

    // Where the arguments of a Call*Method live: after the fixed arguments, in
    // registers and on the stack (the plain form), or in a va_list / jvalue
    // area in guest memory (the V and A forms). Both are walked by signature,
    // because only the signature says where the 64-bit arguments start.
    struct GuestArguments {
        HleCall& call;
        bool from_memory = false;
        // A jvalue array stores every element in an 8-byte slot; a va_list packs
        // the same values in 4-byte words with 8-byte alignment for pairs.
        bool jvalue = false;
        std::uint32_t address = 0;
        std::size_t word = 3;
        bool ok = true;

        std::uint32_t Word() {
            if (!from_memory) {
                return call.Arg(word++);
            }
            std::uint32_t value = 0;
            if (!call.CopyIn(address, &value, sizeof(value))) {
                ok = false;
                return 0;
            }
            address += jvalue ? 8 : 4;
            return value;
        }

        std::uint64_t Wide() {
            if (from_memory && jvalue) {
                std::uint64_t value = 0;
                if (!call.CopyIn(address, &value, sizeof(value))) {
                    ok = false;
                    return 0;
                }
                address += 8;
                return value;
            }
            if (from_memory) {
                address = (address + 7u) & ~std::uint32_t{7};
            } else if ((word & 1) != 0) {
                ++word;
            }
            const std::uint32_t low = Word();
            const std::uint32_t high = Word();
            return (static_cast<std::uint64_t>(high) << 32) | low;
        }
    };

    struct ArgumentValues {
        static constexpr std::size_t kInline = 8;
        std::array<jvalue, kInline> inline_values{};
        std::vector<jvalue> overflow;
        std::size_t count = 0;

        void push_back(const jvalue& value) {
            if (count < kInline) {
                inline_values[count] = value;
            } else {
                if (overflow.empty()) {
                    overflow.assign(inline_values.begin(), inline_values.end());
                }
                overflow.push_back(value);
            }
            ++count;
        }

        std::size_t size() const { return count; }
        bool empty() const { return count == 0; }
        jvalue* data() { return overflow.empty() ? inline_values.data() : overflow.data(); }
        const jvalue* data() const {
            return overflow.empty() ? inline_values.data() : overflow.data();
        }
        jvalue& operator[](std::size_t index) { return data()[index]; }
        const jvalue& operator[](std::size_t index) const { return data()[index]; }
    };

    void ReadArguments(const std::string& signature, GuestArguments& in,
                       ArgumentValues& out) {
        std::size_t at = signature.find('(');
        if (at == std::string::npos) {
            in.ok = false;
            return;
        }
        ++at;
        while (at < signature.size() && signature[at] != ')') {
            const std::size_t start = at;
            while (at < signature.size() && signature[at] == '[') {
                ++at;
            }
            if (at >= signature.size()) {
                in.ok = false;
                return;
            }
            const char kind = signature[at];
            if (kind == 'L') {
                while (at < signature.size() && signature[at] != ';') {
                    ++at;
                }
            }
            ++at;
            const bool object = signature[start] == 'L' || signature[start] == '[';
            jvalue value{};
            if (object) {
                const std::uint32_t handle = in.Word();
                // The guest may have written straight into the copy of an array
                // it is now passing to Java: the copy has to be in Java's object
                // before the call runs, not after.
                FlushMirror(handle);
                value.l = Resolve(handle);
            } else {
                switch (kind) {
                    case 'Z': value.z = static_cast<jboolean>(in.Word()); break;
                    case 'B': value.b = static_cast<jbyte>(in.Word()); break;
                    case 'C': value.c = static_cast<jchar>(in.Word()); break;
                    case 'S': value.s = static_cast<jshort>(in.Word()); break;
                    case 'I': value.i = static_cast<jint>(in.Word()); break;
                    case 'J': value.j = static_cast<jlong>(in.Wide()); break;
                    case 'F': {
                        if (in.jvalue) {
                            const std::uint32_t bits = in.Word();
                            std::memcpy(&value.f, &bits, sizeof(bits));
                        } else {
                            // Variadic float arguments are promoted to double,
                            // which is 8 bytes in r-register pairs.
                            const std::uint64_t bits = in.Wide();
                            double promoted = 0.0;
                            std::memcpy(&promoted, &bits, sizeof(promoted));
                            value.f = static_cast<jfloat>(promoted);
                        }
                        break;
                    }
                    case 'D': {
                        const std::uint64_t bits = in.Wide();
                        std::memcpy(&value.d, &bits, sizeof(bits));
                        break;
                    }
                    default: in.ok = false; return;
                }
            }
            out.push_back(value);
            if (!in.ok) {
                return;
            }
        }
    }

    // The tracer answers "what did this call actually receive", which is the
    // question a silent catch block hides. Arguments are formatted by the
    // signature the guest resolved the method with: a string prints as text, an
    // object as a handle, a number as a number. Nothing here calls guest code.
    void TraceCall(HleCall& call, const MethodRef& ref, const ArgumentValues& values,
                   jobject object) {
        JNIEnv* env = HostEnv();
        std::string text = ClassNameOf(env, object);
        text += ".";
        text += ref.name;
        text += ref.signature;
        text += "(";

        std::vector<char> kinds;
        std::size_t at = ref.signature.find('(');
        while (at != std::string::npos && ++at < ref.signature.size() && ref.signature[at] != ')') {
            const char type = ref.signature[at];
            if (type == '[') {
                while (at < ref.signature.size() && ref.signature[at] == '[') {
                    ++at;
                }
                kinds.push_back('L');
                if (at < ref.signature.size() && ref.signature[at] == 'L') {
                    while (at < ref.signature.size() && ref.signature[at] != ';') {
                        ++at;
                    }
                }
                continue;
            }
            if (type == 'L') {
                while (at < ref.signature.size() && ref.signature[at] != ';') {
                    ++at;
                }
                kinds.push_back('L');
                continue;
            }
            kinds.push_back(type);
        }

        char number[64];
        for (std::size_t index = 0; index < values.size() && index < kinds.size(); ++index) {
            if (index != 0) {
                text += ", ";
            }
            switch (kinds[index]) {
                case 'Z': text += values[index].z != JNI_FALSE ? "true" : "false"; break;
                case 'B':
                    std::snprintf(number, sizeof(number), "%d", static_cast<int>(values[index].b));
                    text += number;
                    break;
                case 'C':
                    std::snprintf(number, sizeof(number), "%u",
                                  static_cast<unsigned>(values[index].c));
                    text += number;
                    break;
                case 'S':
                    std::snprintf(number, sizeof(number), "%d", static_cast<int>(values[index].s));
                    text += number;
                    break;
                case 'I':
                    std::snprintf(number, sizeof(number), "%d", values[index].i);
                    text += number;
                    break;
                case 'J':
                    std::snprintf(number, sizeof(number), "%lld",
                                  static_cast<long long>(values[index].j));
                    text += number;
                    break;
                case 'F':
                    std::snprintf(number, sizeof(number), "%.4f",
                                  static_cast<double>(values[index].f));
                    text += number;
                    break;
                case 'D':
                    std::snprintf(number, sizeof(number), "%.6f", values[index].d);
                    text += number;
                    break;
                default: {
                    jobject value = values[index].l;
                    if (value == nullptr) {
                        text += "null";
                        break;
                    }
                    if (IsString(env, value)) {
                        text += "\"";
                        text += StringOf(env, static_cast<jstring>(value));
                        text += "\"";
                    } else {
                        std::snprintf(number, sizeof(number), "obj@%p",
                                      reinterpret_cast<void*>(value));
                        text += number;
                    }
                    break;
                }
            }
        }
        text += ") pc=";
        text += DescribeGuestAddress(call.Machine().Reg(15));
        text += " lr=";
        text += DescribeGuestAddress(call.Machine().Reg(14));
        // Our own probes must not leave an exception behind for the call that is
        // about to be made; an exception the guest already had pending is not
        // ours to clear and is left alone.
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        armbat::DebugTraceEmit(text);
    }

    // Calls one Java method and hands the result back in the guest's ABI: a
    // float or a double arrives as its bit pattern in r0/r0:r1 (softfp), an
    // object as a reference handle, a long as a pair of words.
    void InvokeCall(HleCall& call, char result, bool is_static, bool nonvirtual,
                    jobject object, jobject type, jmethodID method, jvalue* args,
                    const char* result_descriptor = nullptr) {
        InvokeCallRaw(call, result, is_static, nonvirtual, object, type, method, args,
                      result_descriptor);
        if ((result == 'F' || result == 'I') && !is_static && object != nullptr &&
            HostEnv()->ExceptionCheck()) {
            std::uint32_t answer = 0;
            if (RepairMediaFormatGetter(HostEnv(), object, method, args, &answer)) {
                call.Return(answer);
            }
        }
        // Java may have written into an array whose block the guest is still
        // reading; see ElementsAlias. A call that threw leaves the array in an
        // unknown state, and JNI reads are not allowed with it pending anyway.
        const bool aliases_active = alias_count.load(std::memory_order_acquire) != 0;
        // Stream tracks accept a start threshold only before start, so every
        // guest to Java call must be checked while the helper is present.
        const bool audio_fix = !is_static && object != nullptr && g_audio_helper != nullptr;
        if ((aliases_active || audio_fix) && !HostEnv()->ExceptionCheck()) {
            if (aliases_active) {
                RefreshAliases();
            }
            if (audio_fix) {
                ApplyAudioTrackFix(HostEnv(), object);
            }
        }
    }

    void InvokeCallRaw(HleCall& call, char result, bool is_static, bool nonvirtual,
                       jobject object, jobject type, jmethodID method, jvalue* args,
                       const char* result_descriptor = nullptr) {
        JNIEnv* env = HostEnv();
        switch (result) {
            case 'V':
                if (is_static) {
                    env->CallStaticVoidMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    env->CallNonvirtualVoidMethodA(object, static_cast<jclass>(type), method,
                                                   args);
                } else {
                    env->CallVoidMethodA(object, method, args);
                }
                call.Return(0);
                return;
            case 'Z': {
                jboolean value = 0;
                if (is_static) {
                    value = env->CallStaticBooleanMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualBooleanMethodA(
                        object, static_cast<jclass>(type), method, args);
                } else {
                    value = env->CallBooleanMethodA(object, method, args);
                }
                call.Return(value != JNI_FALSE ? 1 : 0);
                return;
            }
            case 'B': {
                jbyte value = 0;
                if (is_static) {
                    value = env->CallStaticByteMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualByteMethodA(object, static_cast<jclass>(type),
                                                           method, args);
                } else {
                    value = env->CallByteMethodA(object, method, args);
                }
                call.Return(static_cast<std::uint32_t>(static_cast<std::int32_t>(value)));
                return;
            }
            case 'C': {
                jchar value = 0;
                if (is_static) {
                    value = env->CallStaticCharMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualCharMethodA(object, static_cast<jclass>(type),
                                                           method, args);
                } else {
                    value = env->CallCharMethodA(object, method, args);
                }
                call.Return(value);
                return;
            }
            case 'S': {
                jshort value = 0;
                if (is_static) {
                    value = env->CallStaticShortMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualShortMethodA(object, static_cast<jclass>(type),
                                                            method, args);
                } else {
                    value = env->CallShortMethodA(object, method, args);
                }
                call.Return(static_cast<std::uint32_t>(static_cast<std::int32_t>(value)));
                return;
            }
            case 'I': {
                jint value = 0;
                if (is_static) {
                    value = env->CallStaticIntMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualIntMethodA(object, static_cast<jclass>(type),
                                                          method, args);
                } else {
                    value = env->CallIntMethodA(object, method, args);
                }
                call.Return(static_cast<std::uint32_t>(value));
                return;
            }
            case 'J': {
                jlong value = 0;
                if (is_static) {
                    value = env->CallStaticLongMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualLongMethodA(object, static_cast<jclass>(type),
                                                           method, args);
                } else {
                    value = env->CallLongMethodA(object, method, args);
                }
                call.ReturnPair(static_cast<std::uint32_t>(value),
                                static_cast<std::uint32_t>(static_cast<std::uint64_t>(value) >> 32));
                return;
            }
            case 'F': {
                jfloat value = 0;
                if (is_static) {
                    value = env->CallStaticFloatMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualFloatMethodA(object, static_cast<jclass>(type),
                                                            method, args);
                } else {
                    value = env->CallFloatMethodA(object, method, args);
                }
                std::uint32_t bits = 0;
                std::memcpy(&bits, &value, sizeof(bits));
                call.Return(bits);
                return;
            }
            case 'D': {
                jdouble value = 0;
                if (is_static) {
                    value = env->CallStaticDoubleMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualDoubleMethodA(object, static_cast<jclass>(type),
                                                             method, args);
                } else {
                    value = env->CallDoubleMethodA(object, method, args);
                }
                std::uint64_t bits = 0;
                std::memcpy(&bits, &value, sizeof(bits));
                call.ReturnPair(static_cast<std::uint32_t>(bits),
                                static_cast<std::uint32_t>(bits >> 32));
                return;
            }
            default: {
                jobject value = nullptr;
                if (is_static) {
                    value = env->CallStaticObjectMethodA(static_cast<jclass>(type), method, args);
                } else if (nonvirtual) {
                    value = env->CallNonvirtualObjectMethodA(object, static_cast<jclass>(type),
                                                             method, args);
                } else {
                    value = env->CallObjectMethodA(object, method, args);
                }
                call.Return(Handle(env, value, ArrayBytesOf(env, value, result_descriptor), true,
                                   ArrayElementKind(result_descriptor)));
                return;
            }
        }
    }

    // `family` is 0 for an instance call, 1 for nonvirtual, 2 for static; `form`
    // is 0 for the plain varargs entry point, 1 for V (va_list) and 2 for A
    // (jvalue array).
    void CallThrough(HleCall& call, char result, int form, int family) {
        JNIEnv* env = HostEnv();
        jobject object = nullptr;
        jobject type = nullptr;
        std::uint32_t method_id = 0;
        std::size_t first_word = 3;
        if (family == 2) {
            type = Resolve(call.Arg(1));
            method_id = call.Arg(2);
        } else if (family == 1) {
            object = Resolve(call.Arg(1));
            type = Resolve(call.Arg(2));
            method_id = call.Arg(3);
            first_word = 4;
        } else {
            object = Resolve(call.Arg(1));
            method_id = call.Arg(2);
        }
        const MethodRef* found = MethodAt(method_id);
        if (found == nullptr) {
            ARMBAT_LOG_ERROR("Armbat", "jni: call with method id %u of %u", method_id,
                             method_count.load(std::memory_order_relaxed));
            call.Return(0);
            return;
        }
        const MethodRef& ref = *found;
        if (ref.method == nullptr || (family == 2 ? type == nullptr : object == nullptr)) {
            ARMBAT_LOG_ERROR("Armbat",
                                "jni: call %s on null receiver (family=%d)", ref.signature.c_str(),
                                family);
            call.Return(0);
            return;
        }
        GuestArguments arguments{call};
        arguments.word = first_word;
        if (form != 0) {
            arguments.from_memory = true;
            arguments.jvalue = form == 2;
            arguments.address = call.Arg(static_cast<std::size_t>(first_word));
        }
        ArgumentValues values;
        ReadArguments(ref.signature, arguments, values);
        if (!arguments.ok) {
            call.Return(0);
            return;
        }
        if (family != 2 && ref.name == "getPackageManager" &&
            ref.signature == "()Landroid/content/pm/PackageManager;") {
            if (jobject manager = GuestPackageManagerObject()) {
                call.Return(Handle(env, manager));
                return;
            }
        }
        const std::size_t close = ref.signature.find(')');
        const bool has_result = close != std::string::npos && close + 1 < ref.signature.size();
        const char returns = has_result ? ref.signature[close + 1] : 'V';
        if (answering_calls.load(std::memory_order_relaxed) &&
            SilencedJavaCall(env, ref, family, object, type)) {
            if (returns == 'J' || returns == 'D') {
                call.ReturnPair(0, 0);
            } else {
                call.Return(0);
            }
            return;
        }
        const char* result_descriptor =
            has_result ? ref.signature.c_str() + close + 1 : nullptr;
        // The null-object diagnostic names the method it came from and whether
        // the framework threw something the guest then had to deal with.
        // A null answer from the guest's own file reader is silent to the
        // caller, so name the file that was asked for.
        if (ref.name == "getFileDataBytes") {
            if (values.size() == 1 && values[0].l != nullptr) {
                if (LogAllowed("getfiledata", 80)) {
                    const std::string path = StringOf(env, static_cast<jstring>(values[0].l));
                    ARMBAT_LOG_INFO("Armbat",
                                        "jni: getFileDataBytes \"%s\"", path.c_str());
                }
            } else if (LogAllowed("getfiledata-null", 8)) {
                ARMBAT_LOG_INFO("Armbat",
                                    "jni: getFileDataBytes with a null name: lr=0x%08x r0=0x%08x "
                                    "r1=0x%08x r2=0x%08x r3=0x%08x",
                                    current_env_lr, call.Machine().Reg(0), call.Machine().Reg(1),
                                    call.Machine().Reg(2), call.Machine().Reg(3));
            }
        }
        if (armbat::DebugTraceMatches(ref.name.c_str(), ref.signature.c_str())) {
            TraceCall(call, ref, values, object);
        }
        const MethodRef* const previous = current_call;
        current_call = &ref;
        jobject call_type = type;
        jmethodID method = ref.method;
        if (family == 2) {
            const jclass owner = ref.owner.load(std::memory_order_acquire);
            if (owner != nullptr) {
                call_type = owner;
            }
        }
        InvokeCall(call, returns, family == 2, family == 1, object, call_type, method,
                   values.empty() ? nullptr : values.data(), result_descriptor);
        current_call = previous;
    }

    // Reads or writes one field. The field id carries the signature, so all
    // four families (instance/static, get/set) go through this one path.
    // NewObject has the same three shapes as the call family: the plain entry
    // point takes its arguments in registers, V a va_list and A a jvalue array.
    // All three end in the host's NewObjectA, because a guest va_list cannot be
    // forwarded to a host variadic function.
    bool IsPathObjectType(jclass type) {
        JNIEnv* env = HostEnv();
        if (file_class == nullptr) {
            jclass local = env->FindClass("java/io/File");
            if (local == nullptr) {
                env->ExceptionClear();
                return false;
            }
            file_class = static_cast<jclass>(env->NewGlobalRef(local));
            env->DeleteLocalRef(local);
            if (file_class == nullptr) {
                return false;
            }
        }
        return env->IsSameObject(type, file_class) == JNI_TRUE;
    }

    // A string the guest's native half hands its Java half that names a guest
    // file: the plain path, or a `file:` URL around one. Java opens both with
    // the framework's own file classes, where this kernel's mapper never runs,
    // so the name has to arrive already translated. Everything else is returned
    // untouched.
    std::string TranslatedText(const std::string& text) {
        std::string path;
        std::string prefix;
        if (!text.empty() && text[0] == '/') {
            path = text;
        } else if (IsFileUrl(text)) {
            // The scheme, then the authority. An empty authority is the local
            // file system the guest means; a named one is a remote share, which
            // this container does not own and leaves alone.
            std::size_t start = 5;
            if (text.compare(start, 2, "//") == 0) {
                const std::size_t slash = text.find('/', start + 2);
                if (slash == std::string::npos || slash != start + 2) {
                    return text;
                }
                start = slash;
            }
            path = text.substr(start);
            // Java's file handler folds the slashes of the empty authority away,
            // so `file:////sdcard/x` names the same file as `file:///sdcard/x`.
            while (path.size() > 1 && path[0] == '/' && path[1] == '/') {
                path.erase(0, 1);
            }
            prefix = "file://";
        } else {
            return text;
        }
        const std::string mapped = container.MapPath(path);
        if (mapped == path) {
            return text;
        }
        return prefix + mapped;
    }

    static bool IsFileUrl(const std::string& text) {
        if (text.size() < 5) {
            return false;
        }
        constexpr char kScheme[] = "file:";
        for (std::size_t index = 0; index < 5; ++index) {
            char ch = text[index];
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
            if (ch != kScheme[index]) {
                return false;
            }
        }
        return true;
    }

    // A guest's own code spells a path the way a device does --
    // /data/data/<package>, /data/app/<package>-<n>/lib/arm -- while the
    // framework answers paths inside the container's tree. Java and native
    // halves of one application then disagree about where a file is: a
    // descriptor that opens the guest's own saves sees nothing through
    // `new File(<guest path>)`. The translation happens once, where the object
    // is born, and everything derived from it carries the real path.
    jstring TranslatedFilePath(jclass type, const MethodRef& ref, ArgumentValues& values) {
        if (ref.signature != "(Ljava/lang/String;)V" || values.empty() ||
            values[0].l == nullptr) {
            return nullptr;
        }
        JNIEnv* env = HostEnv();
        if (!IsPathObjectType(type)) {
            return nullptr;
        }
        auto* text = static_cast<jstring>(values[0].l);
        const char* raw = env->GetStringUTFChars(text, nullptr);
        if (raw == nullptr) {
            return nullptr;
        }
        const std::string original(raw);
        env->ReleaseStringUTFChars(text, raw);
        const std::string mapped = container.MapPath(original);
        if (mapped == original) {
            return nullptr;
        }
        jstring translated = env->NewStringUTF(mapped.c_str());
        if (translated == nullptr) {
            env->ExceptionClear();
            return nullptr;
        }
        if (LogAllowed("jni-file", 64)) {
            ARMBAT_LOG_INFO("Armbat", "jni: file path %s -> %s", original.c_str(),
                            mapped.c_str());
        }
        return translated;
    }

    // Native code asking a Context for its package manager has to see the archive
    // rather than the container, so the process context answers with the guest one.
    jobject GuestPackageManagerObject() {
        JNIEnv* env = HostEnv();
        struct Redirect {
            jclass helper = nullptr;
            jmethodID method = nullptr;
        };
        static const Redirect redirect = [this, env] {
            Redirect found;
            jclass helper = GuestClass("dev/armbat/GuestActivityThread");
            if (helper != nullptr) {
                found.method = env->GetStaticMethodID(
                    helper, "packageManager", "()Landroid/content/pm/PackageManager;");
                if (found.method == nullptr) {
                    env->ExceptionClear();
                }
            }
            if (found.method != nullptr) {
                found.helper = static_cast<jclass>(env->NewGlobalRef(helper));
            }
            if (helper != nullptr) {
                env->DeleteLocalRef(helper);
            }
            return found;
        }();
        if (redirect.helper == nullptr || redirect.method == nullptr) {
            return nullptr;
        }
        jobject manager = env->CallStaticObjectMethod(redirect.helper, redirect.method);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            if (manager != nullptr) {
                env->DeleteLocalRef(manager);
            }
            return nullptr;
        }
        return manager;
    }

    // Native callers reach ActivityThread through JNI, bypassing the DEX rewrite that
    // points currentApplication at the guest Application.
    bool GuestActivityThreadMethod(jclass type, const std::string& name,
                                   const std::string& signature, jclass* owner,
                                   jmethodID* method) {
        static constexpr char kSignature[] = "()Landroid/app/Application;";
        if (name != "currentApplication" || signature != kSignature) {
            return false;
        }
        JNIEnv* env = HostEnv();
        struct Redirect {
            jclass platform = nullptr;
            jclass guest = nullptr;
            jmethodID method = nullptr;
        };
        static const Redirect redirect = [this, env] {
            Redirect found;
            jclass platform = env->FindClass("android/app/ActivityThread");
            if (platform == nullptr) {
                env->ExceptionClear();
            }
            jclass guest = GuestClass("dev/armbat/GuestActivityThread");
            if (platform != nullptr && guest != nullptr) {
                found.method = env->GetStaticMethodID(guest, "currentApplication", kSignature);
                if (found.method == nullptr) {
                    env->ExceptionClear();
                }
            }
            if (found.method != nullptr) {
                found.platform = static_cast<jclass>(env->NewGlobalRef(platform));
                found.guest = static_cast<jclass>(env->NewGlobalRef(guest));
            }
            if (platform != nullptr) {
                env->DeleteLocalRef(platform);
            }
            if (guest != nullptr) {
                env->DeleteLocalRef(guest);
            }
            return found;
        }();
        if (redirect.guest == nullptr || type == nullptr ||
            env->IsSameObject(type, redirect.platform) != JNI_TRUE) {
            return false;
        }
        *owner = redirect.guest;
        *method = redirect.method;
        return true;
    }

    // The constructor to run when the guest constructs a platform DexClassLoader
    // through JNI: GuestDexClassLoader's, whose staging Android 14 and later
    // require (see GuestClass). GuestClass only covers FindClass; Unity's
    // AndroidJavaObject finds its classes with Class.forName, which answers the
    // platform class. Both classes are resolved once: neither ever unloads.
    bool GuestDexLoaderConstructor(jclass type, const MethodRef& ref, jclass* guest_type,
                                   jmethodID* guest_constructor) {
        static constexpr char kSignature[] =
            "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/ClassLoader;)V";
        struct Loaders {
            jclass platform = nullptr;
            jclass guest = nullptr;
            jmethodID constructor = nullptr;
        };
        if (ref.signature != kSignature) {
            return false;
        }
        JNIEnv* env = HostEnv();
        static const Loaders loaders = [this, env] {
            Loaders found;
            jclass platform = env->FindClass("dalvik/system/DexClassLoader");
            if (platform == nullptr) {
                env->ExceptionClear();
            }
            jclass guest = GuestClass("dev/armbat/GuestDexClassLoader");
            if (platform != nullptr && guest != nullptr) {
                found.constructor = env->GetMethodID(guest, "<init>", kSignature);
                if (found.constructor == nullptr) {
                    env->ExceptionClear();
                }
            }
            if (found.constructor != nullptr) {
                found.platform = static_cast<jclass>(env->NewGlobalRef(platform));
                found.guest = static_cast<jclass>(env->NewGlobalRef(guest));
            }
            if (platform != nullptr) env->DeleteLocalRef(platform);
            if (guest != nullptr) env->DeleteLocalRef(guest);
            return found;
        }();
        if (loaders.guest == nullptr || env->IsSameObject(type, loaders.platform) != JNI_TRUE) {
            return false;
        }
        *guest_type = loaders.guest;
        *guest_constructor = loaders.constructor;
        return true;
    }

    void NewObjectThrough(HleCall& call, int form) {
        JNIEnv* env = HostEnv();
        const jclass type = static_cast<jclass>(Resolve(call.Arg(1)));
        const std::uint32_t method_id = call.Arg(2);
        const MethodRef* found = MethodAt(method_id);
        if (type == nullptr || found == nullptr) {
            ARMBAT_LOG_ERROR("Armbat", "jni: NewObject with constructor id %u of %u", method_id,
                             method_count.load(std::memory_order_relaxed));
            call.Return(0);
            return;
        }
        const MethodRef& ref = *found;
        if (ref.method == nullptr) {
            call.Return(0);
            return;
        }
        if (answering_calls.load(std::memory_order_relaxed) &&
            SilencedJavaCall(env, ref, 2, nullptr, type)) {
            call.Return(0);
            return;
        }
        GuestArguments arguments{call};
        arguments.word = 3;
        if (form != 0) {
            arguments.from_memory = true;
            arguments.jvalue = form == 2;
            arguments.address = call.Arg(3);
        }
        ArgumentValues values;
        ReadArguments(ref.signature, arguments, values);
        if (!arguments.ok) {
            call.Return(0);
            return;
        }
        const MethodRef* const previous = current_call;
        current_call = &ref;
        jstring translated = TranslatedFilePath(type, ref, values);
        if (translated != nullptr) {
            values[0].l = translated;
        }
        jclass created_type = type;
        jmethodID constructor = ref.method;
        GuestDexLoaderConstructor(type, ref, &created_type, &constructor);
        const jobject created =
            env->NewObjectA(created_type, constructor, values.empty() ? nullptr : values.data());
        if (translated != nullptr) {
            env->DeleteLocalRef(translated);
        }
        current_call = previous;
        call.Return(Handle(env, created));
    }

    void FieldThrough(HleCall& call, bool is_static, bool is_set) {
        JNIEnv* env = HostEnv();
        jobject object = nullptr;
        jobject type = nullptr;
        std::uint32_t id = 0;
        if (is_static) {
            type = Resolve(call.Arg(1));
            id = call.Arg(2);
        } else {
            object = Resolve(call.Arg(1));
            id = call.Arg(2);
        }
        const FieldRef* found = FieldAt(id);
        // A null receiver is what a failed call upstream leaves behind; the
        // host would dereference it, so answer with zero instead.
        if (found == nullptr) {
            call.Return(0);
            return;
        }
        const FieldRef& ref = *found;
        if (ref.field == nullptr || (is_static ? type == nullptr : object == nullptr)) {
            ARMBAT_LOG_ERROR("Armbat",
                                "jni: field %s on null receiver (static=%d)", ref.signature.c_str(),
                                is_static ? 1 : 0);
            call.Return(0);
            return;
        }
        const jclass cls = static_cast<jclass>(type);
        const char kind = ref.signature.empty() ? 'I' : ref.signature[0];

        if (is_set) {
            switch (kind) {
                case 'Z': {
                    const jboolean v = call.Arg(3) != 0 ? JNI_TRUE : JNI_FALSE;
                    if (is_static) env->SetStaticBooleanField(cls, ref.field, v);
                    else env->SetBooleanField(object, ref.field, v);
                    break;
                }
                case 'B': {
                    const jbyte v = static_cast<jbyte>(call.Arg(3));
                    if (is_static) env->SetStaticByteField(cls, ref.field, v);
                    else env->SetByteField(object, ref.field, v);
                    break;
                }
                case 'C': {
                    const jchar v = static_cast<jchar>(call.Arg(3));
                    if (is_static) env->SetStaticCharField(cls, ref.field, v);
                    else env->SetCharField(object, ref.field, v);
                    break;
                }
                case 'S': {
                    const jshort v = static_cast<jshort>(call.Arg(3));
                    if (is_static) env->SetStaticShortField(cls, ref.field, v);
                    else env->SetShortField(object, ref.field, v);
                    break;
                }
                case 'I': {
                    const jint v = static_cast<jint>(call.Arg(3));
                    if (is_static) env->SetStaticIntField(cls, ref.field, v);
                    else env->SetIntField(object, ref.field, v);
                    break;
                }
                case 'J': {
                    // env, receiver and field id already fill r0-r3, so AAPCS
                    // has no even register pair left for the value: it arrives
                    // in the first two stack slots, r3 being padding.
                    const jlong v = static_cast<jlong>(
                        (static_cast<std::uint64_t>(call.Arg(5)) << 32) | call.Arg(4));
                    if (is_static) env->SetStaticLongField(cls, ref.field, v);
                    else env->SetLongField(object, ref.field, v);
                    break;
                }
                case 'F': {
                    jfloat v = 0;
                    const std::uint32_t bits = call.Arg(3);
                    std::memcpy(&v, &bits, sizeof(bits));
                    if (is_static) env->SetStaticFloatField(cls, ref.field, v);
                    else env->SetFloatField(object, ref.field, v);
                    break;
                }
                case 'D': {
                    jdouble v = 0;
                    const std::uint64_t bits = (static_cast<std::uint64_t>(call.Arg(5)) << 32) |
                                               call.Arg(4);
                    std::memcpy(&v, &bits, sizeof(bits));
                    if (is_static) env->SetStaticDoubleField(cls, ref.field, v);
                    else env->SetDoubleField(object, ref.field, v);
                    break;
                }
                default: {
                    // The guest may have filled the array through its copy;
                    // Java has to see those bytes, not the ones from before.
                    FlushMirror(call.Arg(3));
                    jobject v = Resolve(call.Arg(3));
                    if (is_static) env->SetStaticObjectField(cls, ref.field, v);
                    else env->SetObjectField(object, ref.field, v);
                    break;
                }
            }
            call.Return(0);
            return;
        }

        switch (kind) {
            case 'Z': {
                const jboolean v = is_static ? env->GetStaticBooleanField(cls, ref.field)
                                             : env->GetBooleanField(object, ref.field);
                call.Return(v != JNI_FALSE ? 1 : 0);
                break;
            }
            case 'B': {
                const jbyte v = is_static ? env->GetStaticByteField(cls, ref.field)
                                          : env->GetByteField(object, ref.field);
                call.Return(static_cast<std::uint32_t>(static_cast<std::int32_t>(v)));
                break;
            }
            case 'C': {
                const jchar v = is_static ? env->GetStaticCharField(cls, ref.field)
                                          : env->GetCharField(object, ref.field);
                call.Return(v);
                break;
            }
            case 'S': {
                const jshort v = is_static ? env->GetStaticShortField(cls, ref.field)
                                           : env->GetShortField(object, ref.field);
                call.Return(static_cast<std::uint32_t>(static_cast<std::int32_t>(v)));
                break;
            }
            case 'I': {
                const jint v = is_static ? env->GetStaticIntField(cls, ref.field)
                                         : env->GetIntField(object, ref.field);
                call.Return(static_cast<std::uint32_t>(v));
                break;
            }
            case 'J': {
                const jlong v = is_static ? env->GetStaticLongField(cls, ref.field)
                                          : env->GetLongField(object, ref.field);
                call.ReturnPair(static_cast<std::uint32_t>(v),
                                static_cast<std::uint32_t>(static_cast<std::uint64_t>(v) >> 32));
                break;
            }
            case 'F': {
                const jfloat v = is_static ? env->GetStaticFloatField(cls, ref.field)
                                           : env->GetFloatField(object, ref.field);
                std::uint32_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                call.Return(bits);
                break;
            }
            case 'D': {
                const jdouble v = is_static ? env->GetStaticDoubleField(cls, ref.field)
                                            : env->GetDoubleField(object, ref.field);
                std::uint64_t bits = 0;
                std::memcpy(&bits, &v, sizeof(bits));
                call.ReturnPair(static_cast<std::uint32_t>(bits),
                                static_cast<std::uint32_t>(bits >> 32));
                break;
            }
            default: {
                jobject v = is_static ? env->GetStaticObjectField(cls, ref.field)
                                      : env->GetObjectField(object, ref.field);
                call.Return(Handle(env, v, ArrayBytesOf(env, v, ref.signature.c_str()), true,
                                   ArrayElementKind(ref.signature.c_str())));
                break;
            }
        }
    }

    // Name of a JNIEnv entry by the number the guest calls it with. A slot with
    // no handler answers null for every request, and the bare number leaves the
    // reader guessing which platform call just disappeared.
    static const char* EnvName(std::size_t index) {
        static const std::array<const char*, kJniTableSize> names = [] {
            std::array<const char*, kJniTableSize> table{};
#include "jni_env_names.inc"
            return table;
        }();
        return index < names.size() ? names[index] : nullptr;
    }

    bool HandleSvc(std::uint32_t svc, A32Machine& machine_ref) {
        if (svc >= kJniVmBase && svc < kJniVmBase + vm_calls.size()) {
            HleCall call(machine_ref, arena);
            const std::size_t index = svc - kJniVmBase;
            if (vm_calls[index]) {
                vm_calls[index](call);
            } else {
                call.Return(0);
            }
            return true;
        }
        if (svc < kJniEnvBase || svc >= kJniEnvBase + kJniTableSize) {
            return false;
        }
        const std::size_t index = svc - kJniEnvBase;
        // A throwable left pending cannot cross into a call the JNI spec forbids
        // with one pending: CheckJNI aborts there (see DropPendingException).
        // The calls it allows keep it, because a guest may tidy up before it
        // looks; the bridge's own JNI for them runs with it set aside.
        jthrowable set_aside = nullptr;
        if (!CallableWithPendingException(index)) {
            char context[48];
            std::snprintf(context, sizeof(context), "before call #%zu", index);
            DropPendingException(HostEnv(), context);
        } else if (!InspectsPendingException(index)) {
            set_aside = SetAsidePendingException(HostEnv());
        }
        // The entry the guest is inside, for the reference bookkeeping to name
        // if it has to. A call into Java can come back into the guest and make
        // env calls of its own, so the entry that was running is put back on the
        // way out. Without that the innermost index outlives its own call and is
        // reported against whatever runs next, and 0 -- no env call in progress
        // -- never comes back, which is the one value the log line tests for.
        const std::size_t outer_env_index = current_env_index;
        const std::uint32_t outer_env_lr = current_env_lr;
        current_env_index = index;
        current_env_lr = machine_ref.Reg(14);
        // Both budgets are checked here. The byte budget is the one an image
        // loader trips: it keeps its reference count low and its arrays huge.
        if (local_ref_count.load(std::memory_order_relaxed) > kLocalRefBudget ||
            local_ref_bytes.load(std::memory_order_relaxed) > kLocalRefBytes) {
            TrimLocalRefs();
        }
        HleCall call(machine_ref, arena);
        if (index < jni_calls.size() && !seen[index].load(std::memory_order_relaxed) &&
            !seen[index].exchange(true, std::memory_order_relaxed)) {
            ARMBAT_LOG_INFO("Armbat",
                                "env call #%zu tid=%d r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x", index,
                                ::gettid(), machine_ref.Reg(0), machine_ref.Reg(1),
                                machine_ref.Reg(2), machine_ref.Reg(3));
        }
        {
            // The ring keeps the call's table index and the pc; the name is
            // rendered only if a hang report asks for it. Formatting a string
            // here ran on every JNI call the guest made, and asset loading makes
            // tens of thousands of them.
            imports.RecordJniCall(static_cast<std::uint32_t>(index), machine_ref.Reg(14));
        }
        if (index < jni_calls.size() && jni_calls[index]) {
            // The guest is about to hand control to Java: what it wrote into a
            // mirrored direct buffer has to be there before Java reads it.
            FlushDirectBuffers();
            // Name the entry for the watchdog the same way an HLE import is
            // named: without it a thread blocked on the Java side of the bridge
            // shows up as "hle=-" and the dump cannot say which platform call
            // owns the thread.
            const char* entry_name = EnvName(index);
            machine_ref.SetHleCall(entry_name != nullptr ? entry_name : "jni");
            jni_calls[index](call);
            machine_ref.SetHleCall(nullptr);
        } else {
            if (!warned[index].exchange(true, std::memory_order_relaxed)) {
                // The entry answers 0 to everything the guest asks, which looks
                // like missing platform data rather than a gap in the bridge;
                // name it so a missing entry is readable straight from a log.
                const char* entry = EnvName(index);
                Log("jni: unimplemented JNIEnv entry #" + std::to_string(index) +
                    (entry != nullptr ? std::string(" (") + entry + ")" : std::string(" (?)")) +
                    " answers 0");
            }
            call.Return(0);
        }
        if (set_aside != nullptr) {
            RestorePendingException(HostEnv(), set_aside);
        }
        current_env_index = outer_env_index;
        current_env_lr = outer_env_lr;
        return true;
    }

    // ---- registration ------------------------------------------------------

    // Method.getDeclaredMethods answers with the class or not at all, so one
    // signature naming a class the archive does not carry hides every native
    // method of that class. The archive's own dex has no such dependency: the
    // loader keeps the dex paths, so it can read them and answer the same
    // question the reflection path would have.
    std::vector<std::string> DexNativeSignatures(JNIEnv* env, const std::string& type_name,
                                                 const std::string& native_name,
                                                 const std::string& wanted_signature) {
        std::vector<std::string> signatures;
        if (loader == nullptr) {
            return signatures;
        }
        jclass loader_class = env->GetObjectClass(loader);
        jmethodID lookup = env->GetMethodID(loader_class, "nativeSignatures",
                                            "(Ljava/lang/String;)[Ljava/lang/String;");
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            lookup = nullptr;
        }
        if (lookup == nullptr) {
            env->DeleteLocalRef(loader_class);
            return signatures;
        }
        jstring descriptor = env->NewStringUTF(type_name.c_str());
        auto lines = static_cast<jobjectArray>(env->CallObjectMethod(loader, lookup, descriptor));
        env->DeleteLocalRef(descriptor);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            lines = nullptr;
        }
        const jsize count = lines != nullptr ? env->GetArrayLength(lines) : 0;
        for (jsize i = 0; i < count; ++i) {
            auto line = static_cast<jstring>(env->GetObjectArrayElement(lines, i));
            const std::string text = StringOf(env, line);
            env->DeleteLocalRef(line);
            const std::size_t space = text.find(' ');
            if (space == std::string::npos || space != native_name.size() ||
                text.compare(0, space, native_name) != 0) {
                continue;
            }
            std::string signature = text.substr(space + 1);
            const std::size_t close = signature.find(')');
            if (!wanted_signature.empty() && close != std::string::npos &&
                signature.substr(1, close - 1) != wanted_signature) {
                continue;
            }
            signatures.push_back(std::move(signature));
        }
        if (lines != nullptr) {
            env->DeleteLocalRef(lines);
        }
        env->DeleteLocalRef(loader_class);
        return signatures;
    }

    // `only`, when given, is bound instead of every library's entry points, to
    // the classes the launch already bound.
    std::string RegisterExports(JNIEnv* env, jobject class_loader,
                                const std::vector<GuestContainer::GuestExport>* only = nullptr) {
        if (only == nullptr) {
            this->loader = env->NewGlobalRef(class_loader);
        }
        // Normally set by loadArchive already; guest threads may be reading it.
        UseHostVm(env);

        jclass class_class = env->FindClass("java/lang/Class");
        jclass method_class = env->FindClass("java/lang/reflect/Method");
        jmethodID get_methods = env->GetMethodID(class_class, "getDeclaredMethods",
                                                 "()[Ljava/lang/reflect/Method;");
        jmethodID method_get_name =
            env->GetMethodID(method_class, "getName", "()Ljava/lang/String;");
        jmethodID method_modifiers = env->GetMethodID(method_class, "getModifiers", "()I");
        jmethodID method_return = env->GetMethodID(method_class, "getReturnType", "()Ljava/lang/Class;");
        jmethodID method_params =
            env->GetMethodID(method_class, "getParameterTypes", "()[Ljava/lang/Class;");
        jmethodID class_name = env->GetMethodID(class_class, "getName", "()Ljava/lang/String;");

        std::string report;
        std::size_t registered = 0;
        std::size_t skipped = 0;

        std::unordered_map<std::string, jclass> classes;
        // One Java_* entry point. It can come from a library the HLE loader
        // mapped or - on the bionic path - from a library the guest's own
        // linker loaded, which is why the source is a plain (symbol, address).
        auto consider = [&](const std::string& symbol, std::uint32_t address) {
            if (symbol.rfind("Java_", 0) != 0) {
                return;
            }
            std::vector<std::string> segments;
            std::string wanted_signature;
            if (!SplitJavaSymbol(symbol, &segments, &wanted_signature)) {
                return;
            }
            if (segments.size() < 2) {
                return;
            }

            // The class part may contain underscores, so try the longest split
            // first and keep the first class the loader knows.
            jclass type = nullptr;
            std::string type_name;
            std::string native_name;
            for (std::size_t split = segments.size() - 1; split >= 1; --split) {
                std::string candidate;
                for (std::size_t i = 0; i < split; ++i) {
                    if (i != 0) {
                        candidate += '/';
                    }
                    candidate += segments[i];
                }
                const std::string descriptor = "L" + candidate + ";";
                const auto known = classes.find(descriptor);
                if (known != classes.end()) {
                    type = known->second;
                    type_name = descriptor;
                } else {
                    jclass found = GuestClass(descriptor, false);
                    classes.emplace(descriptor, found);
                    if (found != nullptr) {
                        type = found;
                        type_name = descriptor;
                    }
                }
                if (type != nullptr) {
                    native_name = segments[split];
                    break;
                }
                if (split == 1) {
                    break;
                }
            }
            if (type == nullptr) {
                ++skipped;
                return;
            }

            // A name can cover several methods: one plain Java method and one
            // native, or several native overloads. RegisterNatives only accepts
            // native methods, so the candidates are filtered by ACC_NATIVE; a
            // mangled argument signature in the symbol then selects the exact
            // overload. A short name that still matches more than one native
            // method binds all of them, which is what dlsym does per method.
            std::vector<std::string> signatures;
            jobjectArray methods =
                static_cast<jobjectArray>(env->CallObjectMethod(type, get_methods));
            if (env->ExceptionCheck()) {
                // Method.getDeclaredMethods answers with the class or not at all,
                // so one signature naming a class the archive does not carry hides
                // every native method of that class. The archive's own dex has no
                // such dependency, so read the signatures from there instead.
                env->ExceptionClear();
                signatures = DexNativeSignatures(env, type_name, native_name, wanted_signature);
            }
            const jsize count = methods != nullptr ? env->GetArrayLength(methods) : 0;
            for (jsize i = 0; i < count; ++i) {
                jobject item = env->GetObjectArrayElement(methods, i);
                jstring name = static_cast<jstring>(env->CallObjectMethod(item, method_get_name));
                const bool named = StringOf(env, name) == native_name;
                env->DeleteLocalRef(name);
                if (!named) {
                    env->DeleteLocalRef(item);
                    continue;
                }
                if ((env->CallIntMethod(item, method_modifiers) & 0x0100) == 0) {
                    env->DeleteLocalRef(item);
                    continue;
                }
                std::string found =
                    SignatureOf(env, item, method_return, method_params, class_name);
                env->DeleteLocalRef(item);
                const std::size_t close = found.find(')');
                if (!wanted_signature.empty() &&
                    found.substr(1, close == std::string::npos ? 0 : close - 1) !=
                        wanted_signature) {
                    continue;
                }
                signatures.push_back(std::move(found));
            }
            if (methods != nullptr) {
                env->DeleteLocalRef(methods);
            }
            if (signatures.empty()) {
                ++skipped;
                return;
            }

            for (const std::string& signature : signatures) {
                natives.push_back(NativeMethod{address, signature, native_name});
                const std::uint32_t id = static_cast<std::uint32_t>(natives.size() - 1);
                void* trampoline = MakeTrampoline(id);
                if (trampoline == nullptr) {
                    report += "no trampoline for " + symbol + "\n";
                    natives.pop_back();
                    continue;
                }
                JNINativeMethod entry{const_cast<char*>(native_name.c_str()),
                                      const_cast<char*>(signature.c_str()), trampoline};
                if (env->RegisterNatives(type, &entry, 1) != JNI_OK) {
                    env->ExceptionClear();
                    natives.pop_back();
                    ++skipped;
                    continue;
                }
                // Registered with ART, so a call can arrive on any thread from
                // now on: the entry has to be published before the pointer is.
                natives_published.store(static_cast<std::uint32_t>(natives.size()),
                                        std::memory_order_release);
                ++registered;
            }
            (void)type_name;
        };

        if (only == nullptr) {
            for (const LoadedLibrary& library : container.Modules().Libraries()) {
                for (const auto& [symbol, address] : container.Loader().Exports(library)) {
                    consider(symbol, address);
                }
            }
        }
        // The bionic path maps libraries with the guest's own linker, so they
        // never appear in the HLE module list. The container resolved their
        // Java_* entry points with dlsym and hands them over here. Iterated as
        // a copy: resolving a Java_* symbol asks the guest class loader for the
        // class, its static initializer may load a library of its own, and that
        // appends to the container's list.
        const std::vector<GuestContainer::GuestExport> exports =
            only != nullptr ? *only : container.BionicExports();
        for (const GuestContainer::GuestExport& entry : exports) {
            // The name binds where ART would find it (GuestContainer::LoadedByJava).
            if (container.Shadowed(entry)) {
                continue;
            }
            consider(entry.symbol, entry.address);
        }

        report += "natives: " + std::to_string(registered) + " registered, " +
                  std::to_string(skipped) + " skipped\n";
        return report;
    }

    static std::string SignatureOf(JNIEnv* env, jobject method, jmethodID method_return,
                                   jmethodID method_params, jmethodID class_name) {
        std::string signature = "(";
        jobjectArray params =
            static_cast<jobjectArray>(env->CallObjectMethod(method, method_params));
        const jsize count = params != nullptr ? env->GetArrayLength(params) : 0;
        for (jsize i = 0; i < count; ++i) {
            jobject type = env->GetObjectArrayElement(params, i);
            signature += DescriptorOf(env, type, class_name);
            env->DeleteLocalRef(type);
        }
        if (params != nullptr) {
            env->DeleteLocalRef(params);
        }
        signature += ")";
        jobject result = env->CallObjectMethod(method, method_return);
        signature += DescriptorOf(env, result, class_name);
        if (result != nullptr) {
            env->DeleteLocalRef(result);
        }
        return signature;
    }

    static std::string DescriptorOf(JNIEnv* env, jobject type, jmethodID class_name) {
        jstring name = static_cast<jstring>(env->CallObjectMethod(type, class_name));
        const std::string text = StringOf(env, name);
        env->DeleteLocalRef(name);
        if (text == "int") return "I";
        if (text == "long") return "J";
        if (text == "boolean") return "Z";
        if (text == "byte") return "B";
        if (text == "char") return "C";
        if (text == "short") return "S";
        if (text == "float") return "F";
        if (text == "double") return "D";
        if (text == "void") return "V";
        if (!text.empty() && text[0] == '[') {
            std::string array = text;
            std::replace(array.begin(), array.end(), '.', '/');
            return array;
        }
        std::string object = text;
        std::replace(object.begin(), object.end(), '.', '/');
        return "L" + object + ";";
    }

};

JniBridge::Impl* JniBridge::Impl::current = nullptr;

std::uint64_t JniBridge::Impl::ArmBatNativeDispatch(std::uint64_t* frame,
                                                    std::uint64_t* stack_args, std::uint32_t id) {
    Impl* bridge = current;
    if (bridge == nullptr) {
        return 0;
    }
    return bridge->Dispatch(frame, stack_args, id);
}

// Whether this container answers `method` instead of calling it. Decided on the
// first call and kept: a native method does not move between images, and the
// list never changes once the guest runs.
bool JniBridge::Impl::AnswersInstead(NativeMethod& method) {
    if (method.answered < 0) {
        std::string where;
        bool match = false;
        if (!silenced_libraries.empty()) {
            where = DescribeGuestAddress(method.entry);
        }
        for (const std::string& library : silenced_libraries) {
            if (library.empty()) {
                continue;
            }
            if (where.find(library) != std::string::npos ||
                method.name.find(library) != std::string::npos) {
                match = true;
                break;
            }
        }
        method.answered = match ? 1 : 0;
        if (match) {
            ARMBAT_LOG_INFO("Armbat", "jni: %s%s answered, not run (%s)", method.name.c_str(),
                            method.signature.c_str(), where.c_str());
        }
    }
    return method.answered == 1;
}

bool JniBridge::Impl::SilencedCallName(const std::string& name) const {
    for (const std::string& entry : silenced_calls) {
        const std::size_t hash = entry.find('#');
        if (hash != std::string::npos &&
            entry.compare(hash + 1, std::string::npos, name) == 0) {
            return true;
        }
    }
    return false;
}

bool JniBridge::Impl::SilencedJavaCall(JNIEnv* env, const MethodRef& ref, int family,
                                       jobject object, jobject type) {
    if (silenced_calls.empty() || !SilencedCallName(ref.name)) {
        return false;
    }
    jclass target = nullptr;
    bool local = false;
    if (family == 2 || family == 1) {
        target = static_cast<jclass>(type);
    }
    if (target == nullptr && object != nullptr) {
        target = env->GetObjectClass(object);
        local = true;
    }
    if (target == nullptr) {
        return false;
    }
    std::set<std::string> names;
    CollectTypeNames(env, target, names, 0);
    if (local) {
        env->DeleteLocalRef(target);
    }
    for (const std::string& entry : silenced_calls) {
        const std::size_t hash = entry.find('#');
        if (hash == std::string::npos ||
            entry.compare(hash + 1, std::string::npos, ref.name) != 0) {
            continue;
        }
        const std::string wanted = entry.substr(0, hash);
        if (names.find(wanted) == names.end()) {
            continue;
        }
        if (LogAllowed("jni-answer-call", 8)) {
            ARMBAT_LOG_INFO("Armbat", "jni: %s.%s answered, not run", wanted.c_str(),
                            ref.name.c_str());
        }
        return true;
    }
    return false;
}

std::string JniBridge::Impl::SilenceLibraries(const std::vector<std::string>& libraries,
                                              const std::vector<std::string>& calls) {
    silenced_libraries = libraries;
    silenced_calls = calls;
    silencing.store(!libraries.empty(), std::memory_order_relaxed);
    answering_calls.store(!calls.empty(), std::memory_order_relaxed);
    // A method registered before this call may carry a decision made against the
    // old list -- an archive library's initializer runs before the launcher gets
    // here -- so every entry is reconsidered on its next call.
    for (NativeMethod& method : natives) {
        method.answered = -1;
    }
    std::string report;
    for (const std::string& library : libraries) {
        if (!library.empty()) {
            report += "silenced: " + library + "\n";
        }
    }
    for (const std::string& call : calls) {
        if (!call.empty()) {
            report += "silenced call: " + call + "\n";
        }
    }
    return report;
}

std::uint64_t JniBridge::Impl::Dispatch(std::uint64_t* frame, std::uint64_t* stack_args,
                                        std::uint32_t id) {
    if (id >= natives_published.load(std::memory_order_acquire)) {
        return 0;
    }
    NativeMethod& method = natives[id];
#if defined(ARMBAT_TRACY)
    // The guest leaves for the platform here: a native that blocks shows up on
    // the timeline by its own name.
    ARMBAT_ZONE("jni");
    ARMBAT_ZONE_RENAME(method.name.c_str(), method.name.size());
#endif
    if (silencing.load(std::memory_order_relaxed) && AnswersInstead(method)) {
        // The method's caller gets a zero: an int or a boolean answer of "no",
        // and a void one ignores it. Nothing else is done on its behalf -- in
        // particular no JNIEnv is built and no direct buffer is refreshed, since
        // no guest code runs.
        return 0;
    }
    JNIEnv* env = HostEnv();
    if (env == nullptr) {
        return 0;
    }

    // Control is about to pass to the guest, so a direct buffer Java refilled
    // since the last native call has to be in the arena copy before it runs.
    RefreshDirectBuffers();

    // ART reads a reference the native returns only after this function is gone,
    // so that one handle is released by the next native call on this thread.
    ReleaseRef(g_deferred_return.handle, g_deferred_return.guest_owned,
               g_deferred_return.generation);
    g_deferred_return = PendingRef{};

    // Everything this call hands the guest lives for exactly this call.
    const std::size_t frame_base = g_local_frames.size();
    g_local_frames.emplace_back();
    struct LocalFrame {
        Impl* self;
        std::size_t base;
        ~LocalFrame() { self->ReleaseLocalFrame(base); }
    } local_frame{this, frame_base};

    // Java is calling in, so no env call of the guest's is in progress. The
    // arguments marshalled below are Java's and may be null for perfectly
    // ordinary reasons, so they must not be reported against whichever entry
    // point the guest happened to go through last.
    struct EnvEntry {
        std::size_t index;
        std::uint32_t lr;
        ~EnvEntry() {
            current_env_index = index;
            current_env_lr = lr;
        }
    } env_entry{current_env_index, current_env_lr};
    current_env_index = 0;
    current_env_lr = 0;

    std::vector<std::uint32_t> args;
    args.push_back(env_pointer);
    // The first argument is the receiver, and it deliberately outlives this
    // call. On a real device the reference to the activity is the same for the
    // whole life of the object, so engines cache it: Monster Hunter's MHIF
    // keeps `this` from StartEngine and calls GetObjectClass on it from
    // onSoundLoop, update2DView and resetString2DView in every later native. A
    // call-scoped handle died with the call, the class came back null, and each
    // of those methods ended up as a zero jmethodID called forty times a second.
    args.push_back(PersistentHandle(env, reinterpret_cast<jobject>(frame[1])));

    std::size_t x = 2;      // x0/x1 are env and this
    std::size_t d = 0;
    std::size_t stack = 0;

    const auto next_int = [&]() -> std::uint32_t {
        if (x < 8) {
            return static_cast<std::uint32_t>(frame[x++]);
        }
        return static_cast<std::uint32_t>(stack_args[stack++]);
    };
    const auto next_pointer = [&]() -> std::uintptr_t {
        if (x < 8) {
            return static_cast<std::uintptr_t>(frame[x++]);
        }
        return static_cast<std::uintptr_t>(stack_args[stack++]);
    };
    const auto next_double_bits = [&]() -> std::uint64_t {
        if (d < 8) {
            return frame[8 + d++];
        }
        return stack_args[stack++];
    };

    const std::string& signature = method.signature;
    // Everything read after the call has to be copied out first: the guest may
    // add natives of its own while this one runs (see the deque above).
    const std::uint32_t entry = method.entry;
    const std::size_t close = signature.find(')');
    const char returns = close != std::string::npos && close + 1 < signature.size()
                             ? signature[close + 1]
                             : 'V';
    std::size_t i = 1;  // skip '('
    while (i < signature.size() && signature[i] != ')') {
        const char type = signature[i];
        switch (type) {
        case 'L':
        case '[': {
            // ART hands a native method its real references, not guest handles:
            // an object argument has to be registered with Handle() so the
            // 32-bit guest can name it. Resolve() here looked up the host pointer
            // as if it were one of our handles and produced null, which is how
            // setUpBreakpad(String) kept receiving a null path.
            char array_kind = 0;
            if (type == 'L') {
                while (i < signature.size() && signature[i] != ';') {
                    ++i;
                }
                ++i;
            } else {
                ++i;  // the '[' the switch stopped at
                if (i < signature.size() && signature[i] == '[') {
                    // Multi dimensional: the guest sees the outer array only,
                    // and there is no primitive payload for it.
                    while (i < signature.size() && signature[i] == '[') {
                        ++i;
                    }
                    if (i < signature.size() && signature[i] == 'L') {
                        while (i < signature.size() && signature[i] != ';') {
                            ++i;
                        }
                        ++i;
                    } else if (i < signature.size()) {
                        ++i;
                    }
                } else if (i < signature.size() && signature[i] == 'L') {
                    while (i < signature.size() && signature[i] != ';') {
                        ++i;
                    }
                    ++i;
                } else if (i < signature.size() && ElementWidth(signature[i]) != 0) {
                    // One dimensional primitive array: the guest may read and
                    // write its payload through the Dalvik object layout.
                    array_kind = signature[i];
                    ++i;
                }
            }
            // ART's own reference from the native method's frame: not ours to
            // delete. A plain object is interned: a device answers the same
            // value for it on the next call, and guests compare values.
            const auto object = reinterpret_cast<jobject>(next_pointer());
            if (env->IsSameObject(object, reinterpret_cast<jobject>(frame[1]))) {
                // The receiver passed to itself is the one reference it already
                // has. Before Android 4.0 the two were the same value and stayed
                // good after the call, so old engines keep the argument.
                args.push_back(args[1]);
                break;
            }
            args.push_back(Handle(env, object, 0, false, array_kind,
                                  /*intern=*/array_kind == 0));
            break;
        }
        case 'F':
            args.push_back(static_cast<std::uint32_t>(next_double_bits()));
            ++i;
            break;
        case 'D': {
            const std::uint64_t bits = next_double_bits();
            if (args.size() % 2 != 0) {
                args.push_back(0);
            }
            args.push_back(static_cast<std::uint32_t>(bits));
            args.push_back(static_cast<std::uint32_t>(bits >> 32));
            ++i;
            break;
        }
        case 'J': {
            // On arm64 a long is one 64-bit x register, not two 32-bit words.
            const std::uint64_t value = next_pointer();
            if (args.size() % 2 != 0) {
                args.push_back(0);  // AAPCS wants 64-bit values on an even slot
            }
            args.push_back(static_cast<std::uint32_t>(value));
            args.push_back(static_cast<std::uint32_t>(value >> 32));
            ++i;
            break;
        }
        case 'Z':
            args.push_back(next_int() & 1u);
            ++i;
            break;
        case 'B':
            args.push_back(static_cast<std::uint32_t>(static_cast<std::int8_t>(next_int())));
            ++i;
            break;
        case 'C':
            args.push_back(next_int() & 0xFFFFu);
            ++i;
            break;
        case 'S':
            args.push_back(static_cast<std::uint32_t>(static_cast<std::int16_t>(next_int())));
            ++i;
            break;
        case 'I':
            args.push_back(next_int());
            ++i;
            break;
        default:
            ++i;
            break;
        }
    }

    // A platform thread -- every ART thread, the engine's own included -- holds
    // host registers, a host stack and host TLS, and none of them can carry an
    // ARM frame. Such a call gets a guest context on that same thread, so the
    // Java methods the native calls back into still run where Android expects
    // them. A call that arrives from a guest thread (a Java method the guest
    // called, coming back in) nests on that thread's machine: it is executing
    // there and cannot be handed to anybody else.
    std::uint32_t r0 = 0;
    std::uint32_t r1 = 0;
    A32Machine* const current = CurrentGuestMachine();
    if (current != nullptr) {
        if (current->Executing()) {
            current->CallNested(entry, args);
        } else {
            current->CallFunction(entry, args);
        }
        r0 = current->Reg(0);
        r1 = current->Reg(1);
    } else if (!container.RunOnGuestThread(entry, args, &r0, &r1)) {
        // Every context is lent to a live platform thread. The engine's own
        // machine is not an alternative: a second thread inside one Jit is what
        // Dynarmic asserts on, and the boot thread's stack and TLS cannot carry
        // this thread's frames anyway. The call is refused, and the Java side
        // sees the null/zero answer a native that ran out of threads would give.
        static std::atomic<int> refused{0};
        if (refused.fetch_add(1, std::memory_order_relaxed) < 8) {
            ARMBAT_LOG_ERROR("Armbat", "jni: no guest context for native 0x%08x %s", entry,
                                signature.c_str());
        }
        r0 = 0;
        r1 = 0;
    }

    // Java reads an array argument as soon as this method returns, so what the
    // guest wrote into its copy has to be in Java's own object by then.
    FlushFrameMirrors(frame_base);

    // Java reads a direct buffer as soon as this method returns, so anything the
    // guest wrote into the arena copy has to be in Java's own memory by then.
    FlushDirectBuffers();
    // ...and the guest reads it after this call returns, so what Java wrote in
    // the meantime has to be in the arena copy.
    RefreshDirectBuffers();

    // The guest answered in its own ABI: int in r0, long/double in r0:r1, an
    // object as one of our handles. ART, on the other side, wants a host jobject
    // in x0 and floating point in d0. Returning the raw r0 handed ART a small
    // handle where it expected a pointer.
    switch (returns) {
        case 'V':
            return 0;
        case 'L':
        case '[': {
            // A native that answers with an array may have built or changed it in
            // the guest copy, and Java reads it as soon as this returns.
            FlushMirror(r0);
            jobject result = Resolve(r0);
            if (result == nullptr) {
                static std::atomic<int> reported{0};
                if (r0 != 0 || reported.fetch_add(1) < 8) {
                    ARMBAT_LOG_WARN("Armbat",
                                        "jni: native 0x%08x %s returned r0=%u (null object)",
                                        entry, signature.c_str(), r0);
                }
            } else {
                DeferReturn(r0);
            }
            return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(result));
        }
        case 'Z':
            return r0 & 1u;
        case 'J':
        case 'D':
            return (static_cast<std::uint64_t>(r1) << 32) | r0;
        case 'F':
            return r0;  // the trampoline moves these bits into s0
        default:
            return r0;
    }
}

JniBridge::JniBridge(GuestContainer& container) : impl_(std::make_unique<Impl>(container)) {
    g_bridge.store(this, std::memory_order_release);
}

JniBridge::~JniBridge() {
    if (g_bridge.load(std::memory_order_acquire) == this) {
        g_bridge.store(nullptr, std::memory_order_release);
    }
    // A trampoline reaches the bridge through this pointer, and a pointer to a
    // destroyed bridge is what ART would call if a native method outlives it.
    if (Impl::current == impl_.get()) {
        Impl::current = nullptr;
    }
    if (impl_->trampolines != nullptr) {
        munmap(impl_->trampolines, kTrampolineStride * kTrampolineCount);
    }
}

JNIEnv* JniBridge::HostEnvironment() const { return HostEnv(); }

void JniBridge::DropGuestException(const char* where) {
    JNIEnv* env = HostEnv();
    if (env == nullptr) {
        return;
    }
    Impl::DropPendingException(env, where);
}

void JniBridge::ReleaseThreadReferences() { impl_->ReleaseThreadRefs(); }

jobject JniBridge::ResolveGuestObject(std::uint32_t handle) const { return impl_->Resolve(handle); }

std::uint32_t JniBridge::KeepObject(JNIEnv* env, jobject object) {
    return impl_->PersistentHandle(env, object);
}

JniBridge* CurrentJniBridge() { return g_bridge.load(std::memory_order_acquire); }

bool JniBridge::Prepare(std::string* error) {
    if (!impl_->Prepare(error)) {
        return false;
    }
    const std::uint32_t env = impl_->env_pointer;
    A32Machine& machine = impl_->machine;
    Impl* self = impl_.get();
    machine.AddSvcHandler(
        [self](std::uint32_t svc, A32Machine& target) { return self->HandleSvc(svc, target); });
    (void)env;
    Impl::current = impl_.get();
    return true;
}

std::string JniBridge::RegisterExports(JNIEnv* env, jobject loader) {
    if (env == nullptr) {
        return "natives: no JNIEnv\n";
    }
    // The start-threshold repair lives in the app's own dex, and this entry point
    // is the one place where the caller's loader -- the application's, not the
    // archive's -- can resolve it. A guest thread cannot: its loader sees only the
    // archive and the framework.
    jclass helper = env->FindClass("dev/armbat/GuestAudio");
    if (helper != nullptr) {
        jmethodID adjust = env->GetStaticMethodID(helper, "adjust", "(Ljava/lang/Object;)V");
        if (adjust != nullptr) {
            g_audio_helper = static_cast<jclass>(env->NewGlobalRef(helper));
            g_audio_adjust = adjust;
        }
        env->DeleteLocalRef(helper);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (g_audio_helper == nullptr && LogAllowed("audio-helper", 2)) {
        ARMBAT_LOG_INFO("Armbat", "audio: start threshold helper unresolved");
    }
    // Framework classes, so any loader resolves them; this is simply a place
    // with an env and nothing pending.
    ResolveMediaFormat(env);
    const std::lock_guard lock(impl_->mutex);
    return impl_->RegisterExports(env, loader);
}

std::string JniBridge::BindSharedExports(JNIEnv* env, const std::string& library) {
    const std::vector<GuestContainer::GuestExport> shared =
        impl_->container.LoadedByJava(library);
    if (env == nullptr || shared.empty()) {
        return {};
    }
    const std::lock_guard lock(impl_->mutex);
    // Before the launch has bound the archive's classes there is nothing to
    // bind into; the launch binds the names the same way when it does.
    if (impl_->loader == nullptr) {
        return {};
    }
    return "natives: loading " + library + " binds " + std::to_string(shared.size()) +
           " shared names as ART resolves them\n" +
           impl_->RegisterExports(env, impl_->loader, &shared);
}

std::string JniBridge::SilenceLibraries(const std::vector<std::string>& libraries,
                                        const std::vector<std::string>& calls) {
    return impl_->SilenceLibraries(libraries, calls);
}

std::uint32_t JniBridge::GuestEnv() const { return impl_->env_pointer; }

std::uint32_t JniBridge::GuestVm() const { return impl_->vm_pointer; }

}  // namespace armbat
