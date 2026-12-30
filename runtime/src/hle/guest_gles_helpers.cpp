#include "guest_gles_internal.h"

#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <set>
#include <string>

#include "armbat/log.h"

namespace armbat {

EglProc HostEglProcAddress(const char* name) {
    using GetProcAddress = EglProc (*)(const char*);
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    static const auto get_proc_address = reinterpret_cast<GetProcAddress>(
        library != nullptr ? ::dlsym(library, "eglGetProcAddress") : nullptr);
    return get_proc_address != nullptr ? get_proc_address(name) : nullptr;
}

EglProc FindEsSymbol(const char* name) {
    static void* es3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    static void* es2 = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    if (es3 != nullptr) {
        if (void* symbol = ::dlsym(es3, name)) {
            return reinterpret_cast<EglProc>(symbol);
        }
    }
    if (es2 != nullptr) {
        if (void* symbol = ::dlsym(es2, name)) {
            return reinterpret_cast<EglProc>(symbol);
        }
    }
    return nullptr;
}

void ReportMissingSymbol(const char* name, bool es1) {
    static std::mutex reported_mutex;
    static std::set<std::string> reported;
    const std::lock_guard lock(reported_mutex);
    const std::string key = (es1 ? "es1:" : "es:") + std::string(name);
    if (reported.insert(key).second) {
        ARMBAT_LOG_WARN("Armbat", "gles: %sentry point %s is not on this driver",
                        es1 ? "ES1 " : "", name);
    }
}

EglProc GlSymbol(const char* name) {
    if (EglProc symbol = FindEsSymbol(name)) {
        return symbol;
    }
    ReportMissingSymbol(name, false);
    return nullptr;
}

EglProc GlExtensionSymbol(const char* name) {
    if (EglProc symbol = FindEsSymbol(name)) {
        return symbol;
    }
    if (EglProc symbol = HostEglProcAddress(name)) {
        return symbol;
    }
    ReportMissingSymbol(name, false);
    return nullptr;
}

// GLES 1.x entry points live in libGLESv1_CM.so, separate from ES2/ES3.
EglProc FindEs1Symbol(const char* name) {
    static void* library = dlopen("libGLESv1_CM.so", RTLD_NOW | RTLD_LOCAL);
    if (library != nullptr) {
        if (void* symbol = ::dlsym(library, name)) {
            return reinterpret_cast<EglProc>(symbol);
        }
    }
    return nullptr;
}

EglProc Gl1Symbol(const char* name) {
    if (EglProc symbol = FindEs1Symbol(name)) {
        return symbol;
    }
    ReportMissingSymbol(name, true);
    return nullptr;
}

EglProc Gl1ExtensionSymbol(const char* name) {
    if (EglProc symbol = FindEs1Symbol(name)) {
        return symbol;
    }
    if (EglProc symbol = HostEglProcAddress(name)) {
        return symbol;
    }
    ReportMissingSymbol(name, true);
    return nullptr;
}

float FloatArg(HleCall& call, std::size_t index) {
    const std::uint32_t bits = call.Arg(index);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

std::atomic<std::uint64_t> g_rejected_buffers{0};

void RejectBuffer(const char* name, std::uint32_t address, std::size_t length) {
    g_rejected_buffers.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 32) {
        ARMBAT_LOG_WARN("Armbat", "gles: %s got unmapped guest range 0x%08x+%zu", name, address,
                        length);
    }
}

// Defined outside the anonymous namespace: the watchdog reads it through the
// header, so the symbol has to stay external.
std::uint64_t GraphicsRejectedBuffers() {
    return g_rejected_buffers.load(std::memory_order_relaxed);
}

std::uint64_t GlesLenParam(HleCall& call, std::size_t index, bool is_signed) {
    const std::uint32_t bits = call.Arg(index);
    if (!is_signed) {
        return bits;
    }
    const std::int32_t value = static_cast<std::int32_t>(bits);
    return value < 0 ? kGlesInvalidLength : static_cast<std::uint64_t>(value);
}

[[maybe_unused]] std::uint64_t GlesLenAdd(std::uint64_t left, std::uint64_t right) {
    if (left == kGlesInvalidLength || right == kGlesInvalidLength ||
        right > kGlesInvalidLength - left) {
        return kGlesInvalidLength;
    }
    return left + right;
}

[[maybe_unused]] std::uint64_t GlesLenSub(std::uint64_t left, std::uint64_t right) {
    if (left == kGlesInvalidLength || right == kGlesInvalidLength || right > left) {
        return kGlesInvalidLength;
    }
    return left - right;
}

std::uint64_t GlesLenMul(std::uint64_t left, std::uint64_t right) {
    if (left == kGlesInvalidLength || right == kGlesInvalidLength) {
        return kGlesInvalidLength;
    }
    if (left != 0 && right > kGlesInvalidLength / left) {
        return kGlesInvalidLength;
    }
    return left * right;
}

std::uint64_t GlesLenDiv(std::uint64_t left, std::uint64_t right) {
    if (left == kGlesInvalidLength || right == kGlesInvalidLength || right == 0) {
        return kGlesInvalidLength;
    }
    return left / right;
}

std::uint32_t GlesFloatBits(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

GlesLeaseBuffer GlesBuffer(HleCall& call, const char* name, std::uint32_t address,
                           std::uint64_t bytes, bool required) {
    GlesLeaseBuffer result;
    if (bytes == kGlesInvalidLength) {
        RejectBuffer(name, address, 0);
        return result;
    }
    if (address == 0) {
        if (required && bytes != 0) {
            RejectBuffer(name, address, static_cast<std::size_t>(bytes));
            return result;
        }
        result.ok = true;
        return result;
    }
    if (bytes == 0) {
        result.ok = true;
        return result;
    }
    result.lease = call.Lease(address, bytes);
    if (!result.lease.ok() || result.lease.data() == nullptr) {
        RejectBuffer(name, address, static_cast<std::size_t>(bytes));
        return result;
    }
    result.data = result.lease.data();
    result.ok = true;
    return result;
}

GlesLeaseBuffer GlesString(HleCall& call, const char* name, std::uint32_t address) {
    GlesLeaseBuffer result;
    if (address == 0) {
        RejectBuffer(name, address, 1);
        return result;
    }
    result.lease = call.LeaseString(address);
    if (!result.lease.ok() || result.lease.data() == nullptr) {
        RejectBuffer(name, address, 1);
        return result;
    }
    result.data = result.lease.data();
    result.ok = true;
    return result;
}

}  // namespace armbat
