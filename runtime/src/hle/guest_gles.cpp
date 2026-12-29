#include <android/log.h>

#include "armbat/log.h"
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_container.h"
#include "armbat/guest_modules.h"
#include "armbat/frame_diagnostics.h"
#include "armbat/hle.h"
#include "armbat/handles.h"
#include "armbat/image_enhance.h"
#include "armbat/pvrtc.h"
#include "armbat/s3tc.h"
#include "armbat/trace.h"

// GLES is forwarded to the host driver. The guest address space is the
// arena and the arena is ordinary host memory, so a guest pointer is already a
// pointer the driver can read and write. Everything else has to be marshalled:
//
//   * EGL objects are 64-bit host pointers and live in the shared handle table,
//     so only plain ints cross the boundary here;
//   * pointers the driver hands back (glGetString, glGetVertexAttribPointerv)
//     are host pointers and have to become guest addresses;
//   * the version string carries the driver's ES 3.x surface because loaders
//     such as glad parse it to decide which entry points to fetch; the ES 3.0
//     core calls this container serves (texture storage, framebuffer ops,
//     glReadBuffer) are forwarded to the host driver, and anything an engine
//     resolves but never calls costs nothing;
//   * the extension list is still filtered and GL_MAJOR/MINOR stay at 2.0, so
//     feature detection that goes through those paths keeps an engine on the
//     subset this container can serve.
//
// Every pointer that comes from the guest is range-checked against the arena
// with the size the driver is about to touch, so a bad guest pointer faults in
// the guest instead of taking the host process down.

namespace armbat {
namespace {

// Extension entry points are not guaranteed to be exported by the GLES libraries;
// Android resolves them through the driver's eglGetProcAddress.
using EglProc = void (*)(void);

EglProc HostEglProcAddress(const char* name) {
    using GetProcAddress = EglProc (*)(const char*);
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    static const auto get_proc_address = reinterpret_cast<GetProcAddress>(
        library != nullptr ? ::dlsym(library, "eglGetProcAddress") : nullptr);
    return get_proc_address != nullptr ? get_proc_address(name) : nullptr;
}

// The ES 3.0 entry points are exported by libGLESv3.so; libGLESv2.so carries the
// ES 2.0 set and, depending on the platform build, an incomplete copy of the 3.0
// one. Resolving through the ES 2.0 library alone left every 3.0 call null --
// glTexStorage2D, glBindSampler, glDrawBuffers, glMapBufferRange and the rest --
// and a null entry point is silently dropped by the handlers below. An engine on
// the 3.0 path then draws from textures that never received storage and presents
// a black frame with no error anywhere in the log. Both libraries are asked, the
// 3.0 one first.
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

// Extension entry points may exist only through the driver's EGL resolver, and
// a non-null result still requires the extension to be supported by the context.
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

template <typename Function>
Function Gl(const char* name) {
    return reinterpret_cast<Function>(GlSymbol(name));
}

template <typename Function>
Function GlExtension(const char* name) {
    return reinterpret_cast<Function>(GlExtensionSymbol(name));
}

int CurrentContextVersion();

bool DriverHasExtension(const char* name);

// GLES 2.0 exposes program binaries only through OES when the extension is present;
// core entry points are valid in an ES 3 context alone.
template <typename Function>
Function GlProgramBinaryEntry(const char* extension, const char* core) {
    const bool es3 = CurrentContextVersion() >= 3;
    if (!es3 && !DriverHasExtension("GL_OES_get_program_binary")) {
        return nullptr;
    }
    if (es3) {
        if (Function function = Gl<Function>(core)) {
            return function;
        }
    }
    if (!DriverHasExtension("GL_OES_get_program_binary")) {
        return nullptr;
    }
    return GlExtension<Function>(extension);
}

// GLES 1.x entry points live in a different host library than the ES2 ones, and
// the fixed-function calls below exist only there. The guest asks EGL for a 1.0
// context, so the driver state those calls touch is the state its draw uses.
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

template <typename Function>
Function Gl1(const char* name) {
    return reinterpret_cast<Function>(Gl1Symbol(name));
}

template <typename Function>
Function Gl1Extension(const char* name) {
    return reinterpret_cast<Function>(Gl1ExtensionSymbol(name));
}

// Client version of the EGL context that is current on this thread, or 0 when
// EGL cannot say. The context is usually created by the guest's Java half,
// which talks to the host EGL directly, so the container never sees that
// eglCreateContext and cannot remember the version at creation time. A GLES 1.x
// context has neither shaders nor the ES2 entry points, and telling an engine
// that it has an ES 3 context sends it down a path the context cannot serve.
int CurrentContextVersion() {
    using GetCurrentDisplay = void* (*)(void);
    using GetCurrentContext = void* (*)(void);
    using QueryContext = int (*)(void*, void*, int, int*);
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        return 0;
    }
    static const auto get_display =
        reinterpret_cast<GetCurrentDisplay>(::dlsym(library, "eglGetCurrentDisplay"));
    static const auto get_context =
        reinterpret_cast<GetCurrentContext>(::dlsym(library, "eglGetCurrentContext"));
    static const auto query_context =
        reinterpret_cast<QueryContext>(::dlsym(library, "eglQueryContext"));
    if (get_display == nullptr || get_context == nullptr || query_context == nullptr) {
        return 0;
    }
    void* display = get_display();
    void* context = get_context();
    int version = 0;
    if (display == nullptr || context == nullptr ||
        query_context(display, context, 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, &version) == 0) {
        return 0;
    }
    return version;
}

// Major version of the current context by the driver's own words. glGetString
// costs microseconds, so the answer is cached per EGL context and thread.
void* CurrentEglContext();

int DriverContextVersion() {
    ARMBAT_ZONE("gles.driver_version");
    void* const context = CurrentEglContext();
    thread_local void* cached_context = nullptr;
    thread_local int cached_version = -1;
    thread_local std::uint64_t cached_generation = 0;
    if (context == nullptr) {
        cached_context = nullptr;
        cached_version = -1;
        cached_generation = 0;
        return 0;
    }
    const std::uint64_t generation = image::ContextGeneration();
    if (context == cached_context && generation == cached_generation && cached_version >= 0) {
        return cached_version;
    }
    static const auto get_string =
        Gl<const unsigned char* (*)(unsigned int)>("glGetString");
    const char* const text =
        get_string != nullptr ? reinterpret_cast<const char*>(get_string(0x1f02 /* GL_VERSION */))
                              : nullptr;
    const char* const digit = text != nullptr ? std::strpbrk(text, "0123456789") : nullptr;
    const int version = digit != nullptr ? *digit - '0' : 0;
    cached_context = context;
    cached_version = version;
    cached_generation = generation;
    return version;
}

// Whether the current context has an extension.
bool ContextHasExtension(const char* name) {
    static const auto get_string =
        Gl<const unsigned char* (*)(unsigned int)>("glGetString");
    const char* const all =
        get_string != nullptr
            ? reinterpret_cast<const char*>(get_string(0x1f03 /* GL_EXTENSIONS */))
            : nullptr;
    return all != nullptr && std::strstr(all, name) != nullptr;
}

// The EGL context current on this thread, or null when EGL cannot say. The
// extension list belongs to a context, not to the process, so it is cached by
// this pointer: a process can hold contexts of different versions, and the
// guest asks index by index through glGetStringi.
void* CurrentEglContext() {
    using GetCurrentContext = void* (*)(void);
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        return nullptr;
    }
    static const auto get_context =
        reinterpret_cast<GetCurrentContext>(::dlsym(library, "eglGetCurrentContext"));
    return get_context != nullptr ? get_context() : nullptr;
}

float FloatArg(HleCall& call, std::size_t index) {
    const std::uint32_t bits = call.Arg(index);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

// A guest range the driver is about to read or write. `valid` is false when the
// guest passed a non-null address whose range is not mapped: that is a guest
// bug, and calling the driver with it would be a host crash, so the call is
// skipped. A null address is a legitimate GL null argument.
struct Buffer {
    void* bytes = nullptr;
    bool valid = true;
};

Buffer GuestBuffer(HleCall& call, std::uint32_t address, std::size_t length) {
    if (address == 0) {
        return Buffer{nullptr, true};
    }
    std::byte* bytes = call.Mapped(address, length);
    return Buffer{bytes, bytes != nullptr};
}

// Draws and uploads the container refused. A rejected draw is a black frame
// that still counts as a draw, so the total is reported next to the graphics
// counters in the watchdog line: an engine that drops every scene draw looks
// exactly like an engine that draws nothing at all, and neither is a bug the
// driver can see.
std::atomic<std::uint64_t> g_rejected_buffers{0};

void RejectBuffer(const char* name, std::uint32_t address, std::size_t length) {
    g_rejected_buffers.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 32) {
        ARMBAT_LOG_WARN("Armbat", "gles: %s got unmapped guest range 0x%08x+%zu", name, address,
                        length);
    }
}

// An engine that reflects a program it could not build passes handle 0 to the
// query calls. The driver answers an invalid handle with an error and leaves the
// out-parameters alone; an engine that then trusts an uninitialized count
// enumerates for millions of iterations, which is indistinguishable from a hang.
// Answering "nothing" keeps the failure cheap, and the call site is worth naming
// once because it means a shader did not come back from the driver.
bool MissingObject(HleCall& call, std::uint32_t handle, const char* function) {
    if (handle != 0) {
        return false;
    }
    static std::mutex seen_mutex;
    static std::set<std::string> seen;
    const std::lock_guard lock(seen_mutex);
    if (seen.insert(function).second) {
        ARMBAT_LOG_WARN("Armbat",
                            "gles: %s called on handle 0 (lr=0x%08x)", function,
                            call.Machine().Reg(14));
    }
    return true;
}

bool CheckBuffer(const char* name, std::uint32_t address, const Buffer& buffer,
                 std::size_t length) {
    if (buffer.valid) {
        return true;
    }
    RejectBuffer(name, address, length);
    return false;
}

// Arrays of names are required when the count is non-zero: the driver writes
// count entries, so a null pointer there is a guest bug rather than GL null.
bool RequireArray(const char* name, std::uint32_t address, const Buffer& buffer,
                  std::size_t length, int count) {
    if (count > 0 && buffer.bytes == nullptr) {
        RejectBuffer(name, address, length);
        return false;
    }
    return CheckBuffer(name, address, buffer, length);
}

std::uint32_t GuestAddress(GuestArena& arena, const void* pointer) {
    const auto base = reinterpret_cast<std::uintptr_t>(arena.Base());
    const auto value = reinterpret_cast<std::uintptr_t>(pointer);
    if (value < base || value - base >= arena.Size()) {
        return 0;
    }
    return static_cast<std::uint32_t>(value - base);
}

// GLES 2.0 attribute list pointers are byte offsets into the bound buffer when
// one is bound and guest addresses otherwise.
void* OffsetOrPointer(HleCall& call, std::uint32_t address, std::uint32_t buffer,
                      std::size_t length, const char* name, bool* ok) {
    *ok = true;
    if (buffer != 0) {
        return reinterpret_cast<void*>(static_cast<std::uintptr_t>(address));
    }
    const Buffer range = GuestBuffer(call, address, length);
    *ok = CheckBuffer(name, address, range, length);
    return range.bytes;
}

// A fixed-function array argument (a matrix, a fog or material colour). Unlike a
// vertex array this is always guest memory and never a buffer offset, and the
// driver dereferences it immediately, so a null or unmapped range is refused
// instead of handed to the host.
template <typename Element, std::size_t Count>
const Element* ArrayArg(HleCall& call, std::uint32_t address, const char* name) {
    const std::size_t length = Count * sizeof(Element);
    const Buffer range = GuestBuffer(call, address, length);
    if (range.bytes == nullptr) {
        RejectBuffer(name, address, length);
        return nullptr;
    }
    return static_cast<const Element*>(range.bytes);
}

// A query out-parameter. The driver writes as many elements as the pname
// decides, so the caller maps the widest answer that pname can produce and the
// range check has to cover exactly that; a shorter mapping lets the driver write
// past the guest buffer that was checked.
template <typename Element>
Element* QueryArg(HleCall& call, std::uint32_t address, std::size_t count, const char* name) {
    const std::size_t length = count * sizeof(Element);
    Element* out = reinterpret_cast<Element*>(call.Mapped(address, length));
    if (out == nullptr) {
        RejectBuffer(name, address, length);
    }
    return out;
}

// Bytes per pixel of a client texture / readback buffer, or 0 for a format the
// helper does not know. A zero makes the caller skip the range check, so the
// table has to cover the ES 3.0 formats as well as the ES 2.0 ones.
std::size_t PixelSize(unsigned format, unsigned type) {
    // Types that pack a whole pixel into one element; the format does not add
    // components on top of them.
    switch (type) {
        case 0x8363:  // GL_UNSIGNED_SHORT_5_6_5
        case 0x8033:  // GL_UNSIGNED_SHORT_4_4_4_4
        case 0x8034:  // GL_UNSIGNED_SHORT_5_5_5_1
            return 2;
        case 0x8368:  // GL_UNSIGNED_INT_2_10_10_10_REV
        case 0x84fa:  // GL_UNSIGNED_INT_24_8
        case 0x8c3b:  // GL_UNSIGNED_INT_10F_11F_11F_REV
        case 0x8c3e:  // GL_UNSIGNED_INT_5_9_9_9_REV
            return 4;
        case 0x8dad:  // GL_FLOAT_32_UNSIGNED_INT_24_8_REV
            return 8;
        default:
            break;
    }
    std::size_t components = 0;
    switch (format) {
        case 0x1903:  // GL_RED
        case 0x8d94:  // GL_RED_INTEGER
            components = 1;
            break;
        case 0x8227:  // GL_RG
        case 0x8228:  // GL_RG_INTEGER
            components = 2;
            break;
        case 0x1907:  // GL_RGB
        case 0x8d98:  // GL_RGB_INTEGER
            components = 3;
            break;
        case 0x1908:  // GL_RGBA
        case 0x8d99:  // GL_RGBA_INTEGER
            components = 4;
            break;
        case 0x190a:  // GL_LUMINANCE_ALPHA
            components = 2;
            break;
        case 0x1909:  // GL_LUMINANCE
        case 0x1906:  // GL_ALPHA
        case 0x1902:  // GL_DEPTH_COMPONENT
        case 0x84f9:  // GL_DEPTH_STENCIL
            components = 1;
            break;
        default:
            return 0;
    }
    std::size_t element = 0;
    switch (type) {
        case 0x1400:  // GL_BYTE
        case 0x1401:  // GL_UNSIGNED_BYTE
            element = 1;
            break;
        case 0x1402:  // GL_SHORT
        case 0x1403:  // GL_UNSIGNED_SHORT
        case 0x140b:  // GL_HALF_FLOAT
        case 0x8d61:  // GL_HALF_FLOAT_OES
            element = 2;
            break;
        case 0x1404:  // GL_INT
        case 0x1405:  // GL_UNSIGNED_INT
        case 0x1406:  // GL_FLOAT
            element = 4;
            break;
        default:
            return 0;
    }
    return components * element;
}

// Where the image sits inside the guest buffer the driver is about to read or
// write. GL_UNPACK_ROW_LENGTH and the skip values move it: a row can be longer
// than the image is wide and the first pixel can start several rows into the
// pointer. Ignoring them makes the check either too short -- the driver reads
// past the checked range -- or too long, and a valid call is refused.
std::size_t ImageSize(unsigned width, unsigned height, unsigned format, unsigned type,
                      int alignment, int row_length = 0, int skip_rows = 0,
                      int skip_pixels = 0) {
    const std::size_t pixel = PixelSize(format, type);
    if (pixel == 0 || width == 0 || height == 0) {
        return 0;
    }
    const std::size_t align = static_cast<std::size_t>(alignment > 0 ? alignment : 1);
    const std::size_t stride =
        static_cast<std::size_t>(row_length > 0 ? row_length : static_cast<int>(width));
    std::size_t row = stride * pixel;
    row = (row + align - 1) / align * align;
    const std::size_t first_row = static_cast<std::size_t>(skip_rows > 0 ? skip_rows : 0);
    const std::size_t first_column =
        static_cast<std::size_t>(skip_pixels > 0 ? skip_pixels : 0);
    const std::size_t first = first_row * row + first_column * pixel;
    return first + static_cast<std::size_t>(height - 1) * row +
           static_cast<std::size_t>(width) * pixel;
}

// The same for a 3D upload: images are padded to GL_UNPACK_IMAGE_HEIGHT rows and
// GL_UNPACK_SKIP_IMAGES of them can precede the first image.
std::size_t ImageSize3D(unsigned width, unsigned height, unsigned depth, unsigned format,
                        unsigned type, int alignment, int row_length, int skip_rows,
                        int skip_pixels, int image_height, int skip_images) {
    const std::size_t slice =
        ImageSize(width, height, format, type, alignment, row_length, skip_rows, skip_pixels);
    if (slice == 0 || depth == 0) {
        return 0;
    }
    const std::size_t pixel = PixelSize(format, type);
    const std::size_t align = static_cast<std::size_t>(alignment > 0 ? alignment : 1);
    const std::size_t stride =
        static_cast<std::size_t>(row_length > 0 ? row_length : static_cast<int>(width));
    std::size_t row = stride * pixel;
    row = (row + align - 1) / align * align;
    const std::size_t rows =
        static_cast<std::size_t>(image_height > 0 ? image_height : static_cast<int>(height));
    const std::size_t image = rows * row;
    const std::size_t first =
        static_cast<std::size_t>(skip_images > 0 ? skip_images : 0) * image;
    return first + slice + static_cast<std::size_t>(depth - 1) * image;
}

// How many elements glGet* writes for this pname. Multi-value state is the
// exception; most queries write one value. A multi-value pname missing from this
// table makes the range check too short and the driver then writes past the
// guest buffer that was checked, so the table has to cover every ES 2.0/3.0
// query that answers with more than one element.
std::size_t ValueCount(unsigned pname) {
    switch (pname) {
        // The fixed-function pipeline answers this query with its matrices, and
        // a matrix is the longest answer any glGet* gives: sixteen elements
        // written into a cell checked for one is sixty bytes past the buffer.
        // glGetFloatv(GL_MODELVIEW_MATRIX) is how an ES 1.x renderer reads its
        // transform back, so this is the common path and not a corner of it.
        case 0x0ba6:  // GL_MODELVIEW_MATRIX
        case 0x0ba7:  // GL_PROJECTION_MATRIX
        case 0x0ba8:  // GL_TEXTURE_MATRIX
        case 0x898d:  // GL_MODELVIEW_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898e:  // GL_PROJECTION_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898f:  // GL_TEXTURE_MATRIX_FLOAT_AS_INT_BITS_OES
            return 16;
        case 0x92be:  // GL_PRIMITIVE_BOUNDING_BOX
            return 8;
        case 0x0ba2:  // GL_VIEWPORT
        case 0x0c10:  // GL_SCISSOR_BOX
        case 0x0c22:  // GL_COLOR_CLEAR_VALUE
        case 0x0c23:  // GL_COLOR_WRITEMASK
        case 0x8005:  // GL_BLEND_COLOR
        case 0x0b00:  // GL_CURRENT_COLOR
        case 0x0b03:  // GL_CURRENT_TEXTURE_COORDS
        case 0x0b53:  // GL_LIGHT_MODEL_AMBIENT
        case 0x0b66:  // GL_FOG_COLOR
            return 4;
        case 0x0b02:  // GL_CURRENT_NORMAL
        case 0x8129:  // GL_POINT_DISTANCE_ATTENUATION
        case 0x91be:  // GL_MAX_COMPUTE_WORK_GROUP_COUNT
        case 0x91bf:  // GL_MAX_COMPUTE_WORK_GROUP_SIZE
            return 3;
        case 0x0b70:  // GL_DEPTH_RANGE
        case 0x0b12:  // GL_SMOOTH_POINT_SIZE_RANGE
        case 0x0b22:  // GL_SMOOTH_LINE_WIDTH_RANGE
        case 0x0d3a:  // GL_MAX_VIEWPORT_DIMS
        case 0x846d:  // GL_ALIASED_POINT_SIZE_RANGE
        case 0x846e:  // GL_ALIASED_LINE_WIDTH_RANGE
            return 2;
        default:
            return 1;
    }
}

// glGetFixedv answers a matrix as 16 elements and every colour, position, plane
// and env parameter as at most 4. A shorter mapping would let the driver write
// past the guest buffer that was checked.
std::size_t FixedQueryCount(unsigned pname) {
    switch (pname) {
        case 0x0ba6:  // GL_MODELVIEW_MATRIX
        case 0x0ba7:  // GL_PROJECTION_MATRIX
        case 0x0ba8:  // GL_TEXTURE_MATRIX
        // Neither of the next four is specified for this entry point:
        // OES_matrix_get names its three matrices for GetIntegerv, and
        // GL_PRIMITIVE_BOUNDING_BOX belongs to ES 3.2, which cannot share a
        // context with an ES1 call. A conformant driver answers INVALID_ENUM
        // and writes nothing. They are named anyway because everywhere else a
        // name missing from this table only asks for more room than the answer
        // needs, which costs nothing, while these four answer with more than
        // the default four and so asked for less: the one direction that lets
        // the driver write past the range that was checked.
        case 0x898d:  // GL_MODELVIEW_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898e:  // GL_PROJECTION_MATRIX_FLOAT_AS_INT_BITS_OES
        case 0x898f:  // GL_TEXTURE_MATRIX_FLOAT_AS_INT_BITS_OES
            return 16;
        case 0x92be:  // GL_PRIMITIVE_BOUNDING_BOX
            return 8;
        // 0x0b70 is GL_DEPTH_RANGE. The table reached it through a 0x0b11
        // labelled GL_DEPTH_RANGE, which is really GL_POINT_SIZE, so the range
        // itself fell to the default and was asked for four.
        case 0x0b70:  // GL_DEPTH_RANGE
        case 0x0b12:  // GL_SMOOTH_POINT_SIZE_RANGE
        case 0x0b22:  // GL_SMOOTH_LINE_WIDTH_RANGE
        case 0x846d:  // GL_ALIASED_POINT_SIZE_RANGE
        case 0x846e:  // GL_ALIASED_LINE_WIDTH_RANGE
            return 2;
        case 0x0b02:  // GL_CURRENT_NORMAL
        case 0x8129:  // GL_POINT_DISTANCE_ATTENUATION
            return 3;
        // Both answer with a single element, and both were asked for more:
        // GL_POINT_SIZE for two, under the comment above, and
        // GL_MATRIX_PALETTE_OES -- the enable bit of OES_matrix_palette rather
        // than a matrix -- for sixteen. Over-asking overran nothing here,
        // because this table's default is longer and not shorter, but a guest
        // whose cell ends the mapping had the query refused instead of served.
        case 0x0b11:  // GL_POINT_SIZE
        case 0x8840:  // GL_MATRIX_PALETTE_OES
            return 1;
        default:
            return 4;
    }
}

// ETC1 is advertised to the guest unconditionally, and the extension spec
// requires the format in both GL_NUM_COMPRESSED_TEXTURE_FORMATS and
// GL_COMPRESSED_TEXTURE_FORMATS. A driver that does not list it would otherwise
// answer with a list that contradicts the extension string the guest was just
// given, and a guest that cross-checks the two skips the pages it was told it
// could upload.
constexpr unsigned kEtc1Format = 0x8d64;  // GL_ETC1_RGB8_OES
constexpr unsigned kPvrtcRgb4Format = 0x8c00;   // GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG
constexpr unsigned kPvrtcRgb2Format = 0x8c01;   // GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG
constexpr unsigned kPvrtcRgba4Format = 0x8c02;  // GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG
constexpr unsigned kPvrtcRgba2Format = 0x8c03;  // GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG

// S3TC/DXT formats are withheld from the guest together with the extension
// names that advertise them: an engine that picks a cooked texture directory
// by capability priority would otherwise prefer DXT assets this container
// does not decode when the archive only carries another format (PVRTC).
bool IsWithheldCompressedFormat(unsigned format) {
    switch (format) {
        case 0x83f0:  // GL_COMPRESSED_RGB_S3TC_DXT1_EXT
        case 0x83f1:  // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
        case 0x83f2:  // GL_COMPRESSED_RGBA_S3TC_DXT3_EXT
        case 0x83f3:  // GL_COMPRESSED_RGBA_S3TC_DXT5_EXT
        case 0x8c4c:  // GL_COMPRESSED_SRGB_S3TC_DXT1_EXT
        case 0x8c4d:  // GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT
        case 0x8c4e:  // GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT
        case 0x8c4f:  // GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT
            return true;
        default:
            return false;
    }
}

// Set for an archive whose manifest says its assets are S3TC. The container
// decodes them then, and only then says so.
std::atomic<bool> g_s3tc_textures{false};

bool IsDecodedS3tcFormat(unsigned format) {
    return format >= 0x83f0 && format <= 0x83f3 &&
           g_s3tc_textures.load(std::memory_order_relaxed);
}

bool IsPvrtcFormat(unsigned format) {
    return format == kPvrtcRgb4Format || format == kPvrtcRgba4Format ||
           format == kPvrtcRgb2Format || format == kPvrtcRgba2Format;
}

// One cap for the count, for the guest buffer sizing and for the append below.
// The three used to read different limits, so a driver listing a full table
// could be told "65 formats" while the list it then filled held 64.
constexpr int kMaxCompressedFormats = 64;

// Above this the driver's list is not read at all: the temporary buffer would be
// sized from a number no real driver produces, and a wrong number would have the
// host call write past whatever was allocated.
constexpr int kMaxDriverFormats = 1024;

// Calls that GLES 1.x has as extensions and later versions in the core. The two
// names are not interchangeable: in a 1.x context the core entry point is an
// empty slot that ends the process, and in a later one the OES name is an
// invalid operation.
struct ExtensionCall {
    const char* oes;
    const char* core;
    const char* extension;
};
constexpr ExtensionCall kGenerateMipmap = {"glGenerateMipmapOES", "glGenerateMipmap",
                                           "GL_OES_framebuffer_object"};
constexpr ExtensionCall kBlendFuncSeparate = {"glBlendFuncSeparateOES", "glBlendFuncSeparate",
                                              "GL_OES_blend_func_separate"};
constexpr ExtensionCall kBlendEquation = {"glBlendEquationOES", "glBlendEquation",
                                          "GL_OES_blend_subtract"};
constexpr ExtensionCall kBlendEquationSeparate = {"glBlendEquationSeparateOES",
                                                  "glBlendEquationSeparate",
                                                  "GL_OES_blend_equation_separate"};

// A driver error the container caused itself, held until the guest asks. Objects
// of this live in GlesState, one per context, because the host error state is per
// context as well.
struct PendingGlError {
    // Four 16-bit errors in arrival order; a slot holds zero when empty.
    std::atomic<std::uint64_t> values{0};
};

void PushGlError(PendingGlError& pending, unsigned int error) {
    if (error == 0) {
        return;
    }
    const std::uint64_t slot = static_cast<std::uint16_t>(error);
    std::uint64_t current = pending.values.load(std::memory_order_relaxed);
    for (;;) {
        std::uint64_t desired = 0;
        bool placed = false;
        for (int shift = 0; shift < 64; shift += 16) {
            if (((current >> shift) & 0xffffu) == 0) {
                desired = current | (slot << shift);
                placed = true;
                break;
            }
        }
        if (!placed) {
            return;
        }
        if (pending.values.compare_exchange_weak(current, desired, std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
            return;
        }
    }
}

unsigned int TakeGlError(PendingGlError& pending) {
    std::uint64_t current = pending.values.load(std::memory_order_acquire);
    for (;;) {
        if ((current & 0xffffu) == 0) {
            return 0;
        }
        const unsigned int error = static_cast<unsigned int>(current & 0xffffu);
        if (pending.values.compare_exchange_weak(current, current >> 16,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
            return error;
        }
    }
}

// These two queries are the container's own. Whatever the driver reports for one
// of them must not be picked up by the guest: a query that fails without a
// current host context leaves an error, and the guest reads it as the answer to
// its own glGetError, which makes a perfectly good draw call look broken.
//
// Taking it away is not enough either: the guest may have an error of its own
// waiting, and glGetError has no way to put one back. So the container keeps an
// error of its own instead. Whatever this code pulls out of the driver is held
// aside, and the guest's glGetError answer is the older of the two -- the error
// the guest earned keeps its place, and the container's own probe is never
// visible to it.
void StashHostError(PendingGlError& pending) {
    const auto take_error = Gl<unsigned int (*)(void)>("glGetError");
    if (take_error == nullptr) {
        return;
    }
    PushGlError(pending, take_error());
}

// The host's entry point for `call` in the current context. When the driver has
// none, the guest gets the GL error of a call that is not supported.
bool DriverHasExtension(const char* name);

template <typename Function>
class HostExtension {
public:
    explicit HostExtension(const ExtensionCall& call)
        : legacy_(Gl1Extension<Function>(call.oes)), core_(Gl<Function>(call.core)),
          extension_(call.extension) {}

    template <typename... Arguments>
    void operator()(PendingGlError& pending, Arguments... arguments) const {
        const bool legacy = CurrentContextVersion() == 1;
        if (legacy && !DriverHasExtension(extension_)) {
            StashHostError(pending);
            PushGlError(pending, 0x0502u /* GL_INVALID_OPERATION */);
            return;
        }
        const Function function = legacy ? legacy_ : core_;
        if (function != nullptr) {
            function(arguments...);
            return;
        }
        StashHostError(pending);
        PushGlError(pending, 0x0502u /* GL_INVALID_OPERATION */);
    }

private:
    Function legacy_;
    Function core_;
    const char* extension_;
};

// The driver's own count, left exactly as the driver reports it: the list below
// is read into a buffer sized from it, so the host call never writes more
// entries than the buffer holds. The caller compares it with kMaxDriverFormats
// before it allocates anything.
int DriverCompressedFormatCountRaw(PendingGlError& pending) {
    const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    if (get_integer == nullptr) {
        return 0;
    }
    int count = 0;
    get_integer(0x86a2 /* GL_NUM_COMPRESSED_TEXTURE_FORMATS */, &count);
    StashHostError(pending);
    return count > 0 ? count : 0;
}

// The driver's list, read into a buffer sized from its own count. Handing the
// host call a fixed 64-entry array is an overflow the moment a driver lists
// more; the caller decides how many of these entries the guest may see.
std::vector<int> DriverCompressedFormats(PendingGlError& pending, int raw) {
    std::vector<int> formats(static_cast<std::size_t>(raw), 0);
    if (raw <= 0) {
        return formats;
    }
    const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    if (get_integer == nullptr) {
        formats.clear();
        return formats;
    }
    get_integer(0x86a3 /* GL_COMPRESSED_TEXTURE_FORMATS */, formats.data());
    StashHostError(pending);
    return formats;
}

// The one list the guest is ever shown. ETC1 goes in first and cannot be pushed
// out by the cap, because the container serves it in software on any driver:
// listing it here is what makes the advertised extension string true. The count
// returned by GL_NUM_COMPRESSED_TEXTURE_FORMATS and the entries written by
// GL_COMPRESSED_TEXTURE_FORMATS both come from this vector, so the two answers
// cannot disagree -- a guest that cross-checked them used to find the extension
// present and the format missing whenever the driver's own table was full.
std::vector<int> AdvertisedCompressedFormats(PendingGlError& pending) {
    std::vector<int> out;
    out.reserve(kMaxCompressedFormats);
    out.push_back(static_cast<int>(kEtc1Format));
    out.push_back(static_cast<int>(kPvrtcRgb4Format));
    out.push_back(static_cast<int>(kPvrtcRgba4Format));
    out.push_back(static_cast<int>(kPvrtcRgb2Format));
    out.push_back(static_cast<int>(kPvrtcRgba2Format));
    for (int format = 0x83f0; format <= 0x83f3; ++format) {
        if (IsDecodedS3tcFormat(static_cast<unsigned>(format))) {
            out.push_back(format);
        }
    }
    const int raw = DriverCompressedFormatCountRaw(pending);
    if (raw > 0 && raw <= kMaxDriverFormats) {
        for (const int format : DriverCompressedFormats(pending, raw)) {
            const unsigned value = static_cast<unsigned>(format);
            if (value == kEtc1Format || value == kPvrtcRgb4Format ||
                value == kPvrtcRgba4Format || value == kPvrtcRgb2Format ||
                value == kPvrtcRgba2Format || IsWithheldCompressedFormat(value)) {
                continue;
            }
            if (static_cast<int>(out.size()) >= kMaxCompressedFormats) {
                break;
            }
            out.push_back(format);
        }
    }
    // A driver that claims more entries than the bounded buffer above can hold
    // is not queried at all: the guest then sees only the format this container
    // decodes itself, which is honest and cannot overrun anything.
    return out;
}

int AdvertisedCompressedFormatCount(PendingGlError& pending) {
    return static_cast<int>(AdvertisedCompressedFormats(pending).size());
}

// The format lists have no fixed length: the driver answers how many entries it
// has, and the guest's buffer is sized from that same number. The number is
// capped so a broken answer cannot ask for an unbounded check.
std::size_t ValueCountQuery(PendingGlError& pending, unsigned pname) {
    unsigned int count_name = 0;
    switch (pname) {
        case 0x86a3: {  // GL_COMPRESSED_TEXTURE_FORMATS
            return static_cast<std::size_t>(AdvertisedCompressedFormatCount(pending));
        }
        case 0x87ff:  // GL_PROGRAM_BINARY_FORMATS
            count_name = 0x87fe;  // GL_NUM_PROGRAM_BINARY_FORMATS
            break;
        case 0x8df8:  // GL_SHADER_BINARY_FORMATS
            count_name = 0x8df9;  // GL_NUM_SHADER_BINARY_FORMATS
            break;
        default:
            return ValueCount(pname);
    }
    const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    if (get_integer == nullptr) {
        return 0;
    }
    int count = 0;
    get_integer(count_name, &count);
    StashHostError(pending);
    if (count <= 0) {
        return 0;
    }
    return count > 64 ? 64u : static_cast<std::size_t>(count);
}

std::size_t IndexSize(unsigned type) {
    switch (type) {
        case 0x1401:  // GL_UNSIGNED_BYTE
            return 1;
        case 0x1403:  // GL_UNSIGNED_SHORT
            return 2;
        case 0x1405:  // GL_UNSIGNED_INT
            return 4;
        default:
            return 0;
    }
}

// Per-container GL state. The string cache exists because the driver's strings
// live on the host and the guest needs a stable copy in its own address space.
// Keeping it here means a second container in the same process never sees the
// previous container's cells.
struct StringCell {
    std::uint32_t address = 0;
    std::string text;
};

struct GlesState {
    std::mutex mutex;
    // Driver errors the container caused while answering the guest: the guest's
    // own pending error keeps precedence, see StashHostError.
    PendingGlError pending_error;
    std::unordered_map<unsigned int, StringCell> strings;
    std::unordered_map<unsigned long long, StringCell> indexed_strings;
    int unpack_alignment = 4;
    int pack_alignment = 4;
    // Pixel store state that moves the first pixel of an image away from the
    // pointer: a row length longer than the image, skipped rows, pixels and
    // images. ES 3.0 engines set them for atlas sub-uploads.
    int unpack_row_length = 0;
    int unpack_skip_rows = 0;
    int unpack_skip_pixels = 0;
    int unpack_image_height = 0;
    int unpack_skip_images = 0;
    int pack_row_length = 0;
    int pack_skip_rows = 0;
    int pack_skip_pixels = 0;
    // A glMapBufferRange range held in a staging cell in the HLE data area,
    // because the driver's own mapping is host memory the guest cannot address.
    // Ranges are identified by the buffer object: an engine maps several buffers
    // through one target (GL_COPY_WRITE_BUFFER is its staging path) and every one
    // of them stays mapped until its own unmap, so a table keyed by target throws
    // away the range that was mapped first.
    struct Mapping {
        std::uint32_t cell = 0;
        std::intptr_t offset = 0;
        std::intptr_t length = 0;
        std::uint32_t buffer = 0;
        unsigned int target = 0;
        bool writable = false;
    };
    // The three tables below are keyed by BufferKey: a buffer's name means
    // something in its share group only.
    std::unordered_map<std::uint64_t, Mapping> mappings;
    // Largest index value an element buffer holds, per index width: a draw with
    // client arrays has no other way to know how far the arrays are read.
    struct IndexMax {
        std::uint32_t bytes = 0;
        std::uint32_t shorts = 0;
        std::uint32_t words = 0;
    };
    std::unordered_map<std::uint64_t, IndexMax> index_max;
    // The bytes of every element buffer, kept because a draw bounds the client
    // vertex arrays by the largest index *it* reads, and only the slice names
    // that. The largest value the buffer ever held is a different number: a
    // buffer reused for a smaller batch still carries the old indices past the
    // slice, and a bound taken from them refuses draws that are perfectly fine.
    std::unordered_map<std::uint64_t, std::vector<std::byte>> element_data;
    // The share group each context was last seen in.
    std::unordered_map<void*, std::uint32_t> share_groups;
};

std::shared_ptr<GlesState> g_gles_state;

// Pixel store state, copied out under the state lock so a call site can compute
// a buffer layout without holding it.
struct PixelStore {
    int alignment = 4;
    int row_length = 0;
    int skip_rows = 0;
    int skip_pixels = 0;
    int image_height = 0;
    int skip_images = 0;
};

PixelStore UnpackStoreLocked(const GlesState& state) {
    PixelStore store;
    store.alignment = state.unpack_alignment;
    store.row_length = state.unpack_row_length;
    store.skip_rows = state.unpack_skip_rows;
    store.skip_pixels = state.unpack_skip_pixels;
    store.image_height = state.unpack_image_height;
    store.skip_images = state.unpack_skip_images;
    return store;
}

PixelStore PackStoreLocked(const GlesState& state) {
    PixelStore store;
    store.alignment = state.pack_alignment;
    store.row_length = state.pack_row_length;
    store.skip_rows = state.pack_skip_rows;
    store.skip_pixels = state.pack_skip_pixels;
    return store;
}

// The query that reads back a glBindBuffer target, for every buffer target of
// ES 3.2 (table 6.1). 0 for anything else, which the driver refuses.
unsigned int BufferBindingQuery(unsigned int target) {
    switch (target) {
        case 0x8892: return 0x8894;  // GL_ARRAY_BUFFER
        case 0x8893: return 0x8895;  // GL_ELEMENT_ARRAY_BUFFER
        case 0x88eb: return 0x88ed;  // GL_PIXEL_PACK_BUFFER
        case 0x88ec: return 0x88ef;  // GL_PIXEL_UNPACK_BUFFER
        case 0x8f36: return 0x8f36;  // GL_COPY_READ_BUFFER, same value as its binding
        case 0x8f37: return 0x8f37;  // GL_COPY_WRITE_BUFFER, same value as its binding
        case 0x8c8e: return 0x8c8f;  // GL_TRANSFORM_FEEDBACK_BUFFER
        case 0x8a11: return 0x8a28;  // GL_UNIFORM_BUFFER
        case 0x92c0: return 0x92c1;  // GL_ATOMIC_COUNTER_BUFFER
        case 0x90ee: return 0x90ef;  // GL_DISPATCH_INDIRECT_BUFFER
        case 0x8f3f: return 0x8f43;  // GL_DRAW_INDIRECT_BUFFER
        case 0x90d2: return 0x90d3;  // GL_SHADER_STORAGE_BUFFER
        case 0x8c2a: return 0x8c2a;  // GL_TEXTURE_BUFFER, same value as its binding
        default: return 0;
    }
}

// The buffer bound to `target`, asked of the driver where it is needed. The
// binding belongs to the current context, and the element buffer to the bound
// vertex array object, so a record of the guest's glBindBuffer calls is wrong
// once either is switched: an offset passes for a guest address, or a guest
// address for an offset.
std::uint32_t BoundBuffer(unsigned int target) {
    ARMBAT_ZONE("gles.bound_buffer");
    static const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    const unsigned int query = BufferBindingQuery(target);
    int bound = 0;
    if (query != 0 && get_integer != nullptr) {
        get_integer(query, &bound);
    }
    return static_cast<std::uint32_t>(bound);
}

// The same for GL_PIXEL_UNPACK_BUFFER and GL_PIXEL_PACK_BUFFER. A context without
// them refuses the query, and the guest would read that error as its own.
std::uint32_t BoundPixelBuffer(unsigned int target) {
    const int version = DriverContextVersion();
    const bool known =
        version >= 3 || (version == 2 && ContextHasExtension("GL_NV_pixel_buffer_object"));
    return known ? BoundBuffer(target) : 0;
}

// Drops what is kept for share groups whose contexts are all gone: a game that
// loses its context on every pause would add a copy of its element buffers each
// time. The caller holds the state mutex.
void ForgetLostGroups(GlesState& state) {
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        return;
    }
    static const auto get_display =
        reinterpret_cast<void* (*)(void)>(::dlsym(library, "eglGetCurrentDisplay"));
    static const auto query_context =
        reinterpret_cast<int (*)(void*, void*, int, int*)>(::dlsym(library, "eglQueryContext"));
    static const auto get_error =
        reinterpret_cast<int (*)(void)>(::dlsym(library, "eglGetError"));
    if (get_display == nullptr || query_context == nullptr || get_error == nullptr) {
        return;
    }
    void* const display = get_display();
    std::erase_if(state.share_groups, [&](const auto& entry) {
        int version = 0;
        return query_context(display, entry.first, 0x3098 /* EGL_CONTEXT_CLIENT_VERSION */,
                             &version) == 0;
    });
    get_error();  // a lost context leaves EGL_BAD_CONTEXT, which is not the guest's
    const auto lost = [&](const auto& entry) {
        const auto group = static_cast<std::uint32_t>(entry.first >> 32);
        return std::none_of(state.share_groups.begin(), state.share_groups.end(),
                            [&](const auto& seen) { return seen.second == group; });
    };
    std::erase_if(state.index_max, lost);
    std::erase_if(state.element_data, lost);
}

// The share group of the current context, 0 without one. EGL has no query for
// it, and the guest's Java half creates contexts the container never sees. So
// each group gets a buffer of the container's own, under a name no generator
// reaches, and its size is the group's number. The caller holds the state mutex.
std::uint32_t ShareGroup(GlesState& state) {
    constexpr unsigned int kMarker = 0x41524d42;
    constexpr unsigned int kArrayBuffer = 0x8892;
    constexpr unsigned int kBufferSize = 0x8764;
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    static const auto get_parameter =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetBufferParameteriv");
    static const auto set_data =
        Gl<void (*)(unsigned int, std::intptr_t, const void*, unsigned int)>("glBufferData");
    static std::atomic<int> last_group{0};
    void* const context = CurrentEglContext();
    if (context == nullptr || bind == nullptr || get_parameter == nullptr ||
        set_data == nullptr) {
        return 0;
    }
    const std::uint32_t bound = BoundBuffer(kArrayBuffer);
    bind(kArrayBuffer, kMarker);
    int group = 0;
    get_parameter(kArrayBuffer, kBufferSize, &group);
    const bool first_seen = group == 0;
    if (first_seen) {
        set_data(kArrayBuffer, ++last_group, nullptr, 0x88e4 /* GL_STATIC_DRAW */);
        get_parameter(kArrayBuffer, kBufferSize, &group);
        StashHostError(state.pending_error);
    }
    bind(kArrayBuffer, bound);
    state.share_groups[context] = static_cast<std::uint32_t>(group);
    if (first_seen) {
        ForgetLostGroups(state);
    }
    return static_cast<std::uint32_t>(group);
}

std::uint64_t BufferKey(std::uint32_t group, std::uint32_t name) {
    return static_cast<std::uint64_t>(group) << 32 | name;
}

// Largest upload the container copies through the data area. Staging is the
// fallback for a range that is not entirely mapped, not the normal path.
constexpr std::size_t kMaxStagedBytes = 32u << 20;

// The driver reads guest pixels through the fastmem view, so a range that is not
// entirely mapped must not reach it: the read would run past the mapping and
// take the host process down. The image itself can still be valid -- an engine
// uploads a sub-rectangle of an atlas, or the tail of a buffer it allocated
// flat -- so the mapped bytes are copied into a staging block and the rest is
// zeroed instead of dropping the upload.
class StagedRead {
public:
    StagedRead(HleRegistry& registry, HleCall& call, std::uint32_t address, std::size_t length)
        : registry_(registry) {
        if (length == 0) {
            ok_ = true;
            return;
        }
        // A null pixels argument is legal on the upload paths: allocate the
        // storage without data. Staging a zero-filled block for it would copy
        // megabytes for every mip level of a texture that has none.
        if (address == 0) {
            ok_ = true;
            return;
        }
        if (static_cast<std::uint64_t>(address) + length > 0xffffffffull) {
            return;
        }
        if (std::byte* mapped = call.Mapped(address, length)) {
            bytes_ = mapped;
            ok_ = true;
            return;
        }
        if (length > kMaxStagedBytes) {
            return;
        }
        cell_ = registry_.AllocateData(static_cast<std::uint32_t>(length));
        if (cell_ == 0) {
            return;
        }
        auto* staging = static_cast<std::byte*>(registry_.Arena().Ptr(cell_));
        if (staging == nullptr) {
            registry_.ReleaseData(cell_);
            cell_ = 0;
            return;
        }
        std::memset(staging, 0, length);
        // Copy what is mapped one page at a time: the range also straddles the
        // end of a mapping, and the pages before it still hold the pixels.
        for (std::size_t offset = 0; offset < length;) {
            const std::size_t to_page = 4096 - ((address + offset) & 4095u);
            const std::size_t chunk = to_page < length - offset ? to_page : length - offset;
            if (std::byte* source =
                    call.Mapped(static_cast<std::uint32_t>(address + offset), chunk)) {
                std::memcpy(staging + offset, source, chunk);
            }
            offset += chunk;
        }
        bytes_ = staging;
        ok_ = true;
    }

    ~StagedRead() {
        if (cell_ != 0) {
            registry_.ReleaseData(cell_);
        }
    }

    StagedRead(const StagedRead&) = delete;
    StagedRead& operator=(const StagedRead&) = delete;

    std::byte* bytes() const { return bytes_; }
    bool ok() const { return ok_; }

private:
    HleRegistry& registry_;
    std::uint32_t cell_ = 0;
    std::byte* bytes_ = nullptr;
    bool ok_ = false;
};

// Largest index value in an element buffer, for every index width. A draw that
// reads a client-side vertex array with an element buffer bound has no other way
// to know how far that array is read: the driver resolves the indices itself.
GlesState::IndexMax ScanIndexMax(const std::byte* data, std::size_t length) {
    GlesState::IndexMax out;
    if (data == nullptr) {
        return out;
    }
    for (std::size_t i = 0; i < length; ++i) {
        const auto value = static_cast<std::uint32_t>(data[i]);
        if (value > out.bytes) {
            out.bytes = value;
        }
    }
    for (std::size_t i = 0; i + 1 < length; i += 2) {
        std::uint16_t value = 0;
        std::memcpy(&value, data + i, sizeof(value));
        if (value > out.shorts) {
            out.shorts = value;
        }
    }
    for (std::size_t i = 0; i + 3 < length; i += 4) {
        std::uint32_t value = 0;
        std::memcpy(&value, data + i, sizeof(value));
        if (value > out.words) {
            out.words = value;
        }
    }
    return out;
}

// Keeps the element-buffer index bounds current. A draw that reads client-side
// vertex arrays needs the largest index the buffer can hold; reading it back from
// the driver at draw time would stall the pipeline, so the bound is taken when
// the buffer is uploaded.
void UpdateIndexMax(const std::shared_ptr<GlesState>& state, unsigned int target,
                    std::size_t length, bool replace, const std::byte* data) {
    if (target != 0x8893) {  // GL_ELEMENT_ARRAY_BUFFER
        return;
    }
    const std::uint32_t name = BoundBuffer(target);
    if (name == 0) {
        return;
    }
    const GlesState::IndexMax scan = ScanIndexMax(data, length);
    const std::lock_guard lock(state->mutex);
    GlesState::IndexMax& cell = state->index_max[BufferKey(ShareGroup(*state), name)];
    if (replace) {
        cell = scan;
        return;
    }
    // A partial update can only raise the bound: an over-estimate keeps the check
    // valid, an under-estimate would let a bad index through unread.
    if (scan.bytes > cell.bytes) cell.bytes = scan.bytes;
    if (scan.shorts > cell.shorts) cell.shorts = scan.shorts;
    if (scan.words > cell.words) cell.words = scan.words;
}

// Keeps the copy of an element buffer current. The shadow is what makes the
// bounds check exact: a draw names a slice, and the indices inside that slice are
// all it can reach.
void UpdateElementData(const std::shared_ptr<GlesState>& state, unsigned int target,
                       std::size_t offset, std::size_t length, bool replace,
                       const std::byte* data) {
    if (target != 0x8893) {  // GL_ELEMENT_ARRAY_BUFFER
        return;
    }
    const std::uint32_t name = BoundBuffer(target);
    if (name == 0) {
        return;
    }
    const std::lock_guard lock(state->mutex);
    std::vector<std::byte>& shadow = state->element_data[BufferKey(ShareGroup(*state), name)];
    if (replace) {
        shadow.assign(length, std::byte{0});
    } else if (shadow.size() < offset + length) {
        shadow.resize(offset + length, std::byte{0});
    }
    if (data != nullptr && length != 0) {
        std::memcpy(shadow.data() + offset, data, length);
    }
}

// Largest index in the slice of an element buffer a draw reads, or false when the
// container never saw that slice written.
bool ScanElementSlice(const std::shared_ptr<GlesState>& state, unsigned int buffer,
                      std::size_t offset, int count, std::size_t index_size,
                      std::uint64_t* max_index) {
    if (buffer == 0 || index_size == 0 || count <= 0) {
        return false;
    }
    const std::size_t length = static_cast<std::size_t>(count) * index_size;
    const std::lock_guard lock(state->mutex);
    const auto found = state->element_data.find(BufferKey(ShareGroup(*state), buffer));
    if (found == state->element_data.end()) {
        return false;
    }
    const std::vector<std::byte>& shadow = found->second;
    if (offset > shadow.size() || length > shadow.size() - offset) {
        return false;
    }
    const std::byte* bytes = shadow.data() + offset;
    std::uint64_t largest = 0;
    for (int i = 0; i < count; ++i) {
        const std::byte* at = bytes + static_cast<std::size_t>(i) * index_size;
        std::uint32_t value = 0;
        if (index_size == 1) {
            value = std::to_integer<unsigned char>(at[0]);
        } else if (index_size == 2) {
            std::uint16_t half = 0;
            std::memcpy(&half, at, sizeof(half));
            value = half;
        } else {
            std::memcpy(&value, at, sizeof(value));
        }
        if (value > largest) {
            largest = value;
        }
    }
    *max_index = largest;
    return true;
}

// Bytes one vertex array element occupies in guest memory.
std::size_t AttributeElementSize(unsigned int type) {
    switch (type) {
        case 0x1400:  // GL_BYTE
        case 0x1401:  // GL_UNSIGNED_BYTE
            return 1;
        case 0x1402:  // GL_SHORT
        case 0x1403:  // GL_UNSIGNED_SHORT
        case 0x140b:  // GL_HALF_FLOAT
            return 2;
        case 0x1404:  // GL_INT
        case 0x1405:  // GL_UNSIGNED_INT
        case 0x1406:  // GL_FLOAT
        case 0x8368:  // GL_UNSIGNED_INT_2_10_10_10_REV
        case 0x8d9f:  // GL_INT_2_10_10_10_REV
            return 4;
        default:
            return 0;
    }
}

// An enabled vertex array without a buffer, which the driver reads from client
// memory.
struct ClientArray {
    const void* pointer = nullptr;
    int size = 0;
    int type = 0;
    int stride = 0;
    int attribute = -1;  // -1 for the arrays of a GLES 1.x context
    int unit = -1;       // the texture unit of a GL_TEXTURE_COORD_ARRAY
};

// The names of a GLES 1.x array.
struct FixedArrayNames {
    unsigned int enabled, size, type, stride, pointer, buffer;
};
constexpr FixedArrayNames kVertexArray{0x8074, 0x807a, 0x807b, 0x807c, 0x808e, 0x8896};
constexpr FixedArrayNames kNormalArray{0x8075, 0, 0x807e, 0x807f, 0x808f, 0x8897};
constexpr FixedArrayNames kColorArray{0x8076, 0x8081, 0x8082, 0x8083, 0x8090, 0x8898};
constexpr FixedArrayNames kTexCoordArray{0x8078, 0x8088, 0x8089, 0x808a, 0x8092, 0x889a};

std::vector<ClientArray> FixedClientArrays() {
    static const auto is_enabled = Gl1<unsigned char (*)(unsigned int)>("glIsEnabled");
    static const auto get_integer = Gl1<void (*)(unsigned int, int*)>("glGetIntegerv");
    static const auto get_pointer = Gl1<void (*)(unsigned int, void**)>("glGetPointerv");
    static const auto select_unit = Gl1<void (*)(unsigned int)>("glClientActiveTexture");
    std::vector<ClientArray> arrays;
    if (is_enabled == nullptr || get_integer == nullptr || get_pointer == nullptr ||
        select_unit == nullptr) {
        return arrays;
    }
    const auto add = [&](const FixedArrayNames& names, int unit) {
        int buffer = 0;
        if (is_enabled(names.enabled) == 0) {
            return;
        }
        get_integer(names.buffer, &buffer);
        if (buffer != 0) {
            return;
        }
        ClientArray array;
        array.size = 3;  // a normal
        array.unit = unit;
        if (names.size != 0) {
            get_integer(names.size, &array.size);
        }
        get_integer(names.type, &array.type);
        get_integer(names.stride, &array.stride);
        void* pointer = nullptr;
        get_pointer(names.pointer, &pointer);
        array.pointer = pointer;
        arrays.push_back(array);
    };
    add(kVertexArray, -1);
    add(kNormalArray, -1);
    add(kColorArray, -1);
    int units = 0;
    int current = 0;
    get_integer(0x84e2 /* GL_MAX_TEXTURE_UNITS */, &units);
    get_integer(0x84e1 /* GL_CLIENT_ACTIVE_TEXTURE */, &current);
    for (int unit = 0; unit < units; ++unit) {
        select_unit(0x84c0u /* GL_TEXTURE0 */ + static_cast<unsigned int>(unit));
        add(kTexCoordArray, unit);
    }
    select_unit(static_cast<unsigned int>(current));
    return arrays;
}

// GL_MAX_VERTEX_ATTRIBS belongs to the current context; the query is cached per
// thread and EGL context because it costs more than the attribute queries.
int MaxVertexAttribs() {
    static const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    void* const context = CurrentEglContext();
    thread_local void* cached_context = nullptr;
    thread_local int cached_limit = -1;
    thread_local std::uint64_t cached_generation = 0;
    if (context == nullptr) {
        cached_context = nullptr;
        cached_limit = -1;
        cached_generation = 0;
        return 0;
    }
    if (get_integer == nullptr) {
        return 0;
    }
    const std::uint64_t generation = image::ContextGeneration();
    if (context == cached_context && generation == cached_generation && cached_limit >= 0) {
        return cached_limit;
    }
    int limit = 0;
    get_integer(0x8869 /* GL_MAX_VERTEX_ATTRIBS */, &limit);
    cached_context = context;
    cached_limit = limit;
    cached_generation = generation;
    return limit;
}

// The client arrays of the next draw, asked of the driver: they belong to the
// current context and its vertex array object, and a record of the guest's calls
// can miss one after either is switched.
std::vector<ClientArray> ClientArrays() {
    ARMBAT_ZONE("gles.client_arrays");
    static const auto get_attrib =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetVertexAttribiv");
    static const auto get_pointer =
        Gl<void (*)(unsigned int, unsigned int, void**)>("glGetVertexAttribPointerv");
    std::vector<ClientArray> arrays;
    const int version = DriverContextVersion();
    if (version == 1) {
        return FixedClientArrays();
    }
    if (version == 0 || get_attrib == nullptr || get_pointer == nullptr) {
        return arrays;
    }
    const int count = MaxVertexAttribs();
    for (int i = 0; i < count; ++i) {
        const auto index = static_cast<unsigned int>(i);
        int enabled = 0;
        int buffer = 0;
        get_attrib(index, 0x8622 /* GL_VERTEX_ATTRIB_ARRAY_ENABLED */, &enabled);
        if (enabled == 0) {
            continue;
        }
        get_attrib(index, 0x889f /* GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */, &buffer);
        if (buffer != 0) {
            continue;
        }
        ClientArray array;
        array.attribute = i;
        get_attrib(index, 0x8623 /* GL_VERTEX_ATTRIB_ARRAY_SIZE */, &array.size);
        get_attrib(index, 0x8625 /* GL_VERTEX_ATTRIB_ARRAY_TYPE */, &array.type);
        get_attrib(index, 0x8624 /* GL_VERTEX_ATTRIB_ARRAY_STRIDE */, &array.stride);
        void* pointer = nullptr;
        get_pointer(index, 0x8645 /* GL_VERTEX_ATTRIB_ARRAY_POINTER */, &pointer);
        array.pointer = pointer;
        arrays.push_back(array);
    }
    return arrays;
}

// Active attribute slots of the current program, read fresh for one refused draw.
struct ActiveAttributes {
    bool known = false;
    std::vector<unsigned char> slots;
};

// Host reflection of the current program; no program state is kept between draws.
ActiveAttributes ProgramActiveAttributes() {
    static const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    static const auto get_program =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetProgramiv");
    static const auto get_active =
        Gl<void (*)(unsigned int, unsigned int, int, int*, int*, unsigned int*, char*)>(
            "glGetActiveAttrib");
    static const auto get_location = Gl<int (*)(unsigned int, const char*)>("glGetAttribLocation");
    ActiveAttributes result;
    if (get_integer == nullptr || get_program == nullptr || get_active == nullptr ||
        get_location == nullptr) {
        return result;
    }
    const int max_slots = MaxVertexAttribs();
    if (max_slots <= 0) {
        return result;
    }
    int current = 0;
    get_integer(0x8b8d /* GL_CURRENT_PROGRAM */, &current);
    if (current == 0) {
        return result;  // a program pipeline cannot be reduced to one active list
    }
    const auto program = static_cast<unsigned int>(current);
    int linked = 0;
    get_program(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
    if (linked == 0) {
        return result;  // failed link or binary load leaves no trustworthy list
    }
    int count = 0;
    int longest = 0;  // with the terminating zero
    get_program(program, 0x8b89 /* GL_ACTIVE_ATTRIBUTES */, &count);
    get_program(program, 0x8b8a /* GL_ACTIVE_ATTRIBUTE_MAX_LENGTH */, &longest);
    if (count < 0 || count > 4096 || longest < 0 || longest > (1 << 20) ||
        (count > 0 && longest == 0)) {
        return result;
    }
    std::vector<unsigned char> slots(static_cast<std::size_t>(max_slots), 0);
    if (count > 0) {
        std::vector<char> name(static_cast<std::size_t>(longest), '\0');
        for (int i = 0; i < count; ++i) {
            int size = 0;
            unsigned int type = 0;
            get_active(program, static_cast<unsigned int>(i), longest, nullptr, &size, &type,
                       name.data());
            int columns = 1;  // a matrix takes one attribute per column
            switch (type) {
                case 0x1406:  // GL_FLOAT
                case 0x1404:  // GL_INT
                case 0x1405:  // GL_UNSIGNED_INT
                case 0x8b50: case 0x8b51: case 0x8b52:  // GL_FLOAT_VEC2..4
                case 0x8b53: case 0x8b54: case 0x8b55:  // GL_INT_VEC2..4
                case 0x8dc6: case 0x8dc7: case 0x8dc8:  // GL_UNSIGNED_INT_VEC2..4
                    break;
                case 0x8b5a: case 0x8b65: case 0x8b66: columns = 2; break;  // GL_FLOAT_MAT2*
                case 0x8b5b: case 0x8b67: case 0x8b68: columns = 3; break;  // GL_FLOAT_MAT3*
                case 0x8b5c: case 0x8b69: case 0x8b6a: columns = 4; break;  // GL_FLOAT_MAT4*
                default:
                    return result;  // unknown type: check every enabled array
            }
            if (name.size() >= 3 && std::strncmp(name.data(), "gl_", 3) == 0) {
                continue;  // built-in inputs such as gl_VertexID take no generic slot
            }
            const int first = get_location(program, name.data());
            if (first < 0 || first >= max_slots || size <= 0 ||
                size > (max_slots - first) / columns) {
                return result;  // incomplete reflection: check every enabled array
            }
            const int span = columns * size;
            for (int offset = 0; offset < span; ++offset) {
                slots[static_cast<std::size_t>(first + offset)] = 1;
            }
        }
    }
    result.known = true;
    result.slots = std::move(slots);
    return result;
}

// Whether a GLES 1.x draw samples a texture on `unit`.
bool UnitSamplesTexture(int unit) {
    static const auto is_enabled = Gl1<unsigned char (*)(unsigned int)>("glIsEnabled");
    static const auto get_integer = Gl1<void (*)(unsigned int, int*)>("glGetIntegerv");
    static const auto select_unit = Gl1<void (*)(unsigned int)>("glActiveTexture");
    if (is_enabled == nullptr || get_integer == nullptr || select_unit == nullptr) {
        return true;
    }
    int current = 0;
    int cube_map = 0;
    get_integer(0x84e0 /* GL_ACTIVE_TEXTURE */, &current);
    select_unit(0x84c0u /* GL_TEXTURE0 */ + static_cast<unsigned int>(unit));
    // A bound cube map counts as sampled: a Mali-G715 answers glIsEnabled for
    // cube maps with GL_INVALID_ENUM.
    if (ContextHasExtension("GL_OES_texture_cube_map")) {
        get_integer(0x8514 /* GL_TEXTURE_BINDING_CUBE_MAP_OES */, &cube_map);
    }
    const bool samples = cube_map != 0 || is_enabled(0x0de1 /* GL_TEXTURE_2D */) != 0 ||
                         (ContextHasExtension("GL_OES_EGL_image_external") &&
                          is_enabled(0x8d65 /* GL_TEXTURE_EXTERNAL_OES */) != 0);
    select_unit(static_cast<unsigned int>(current));
    return samples;
}

// A guest can leave an array enabled that the draw never reads, with a pointer
// that is long gone: a device draws it. Reflection runs only for a refused range.
bool ValidateDrawArrays(HleCall& call, GuestArena& arena, const std::vector<ClientArray>& arrays,
                        const char* name, std::uint64_t max_index) {
    ARMBAT_ZONE("gles.validate_draw");
    ActiveAttributes program;
    bool program_ready = false;
    for (const ClientArray& array : arrays) {
        const std::size_t element = AttributeElementSize(static_cast<unsigned int>(array.type));
        if (element == 0 || array.size <= 0) {
            continue;
        }
        const std::uint32_t address = GuestAddress(arena, array.pointer);
        if (address == 0 && array.pointer != nullptr) {
            continue;  // set by the guest's Java half, from memory of its own
        }
        const std::uint64_t stride =
            array.stride > 0 ? static_cast<std::uint64_t>(array.stride)
                             : static_cast<std::uint64_t>(array.size) * element;
        const std::uint64_t length =
            max_index * stride + static_cast<std::uint64_t>(array.size) * element;
        const bool mapped =
            address + length <= 0xffffffffull &&
            call.Mapped(address, static_cast<std::size_t>(length)) != nullptr;
        if (mapped) {
            continue;
        }
        bool reads = true;
        if (array.attribute < 0) {
            reads = array.unit < 0 || UnitSamplesTexture(array.unit);
        } else {
            if (!program_ready) {
                program = ProgramActiveAttributes();
                program_ready = true;
            }
            reads = !program.known ||
                    static_cast<std::size_t>(array.attribute) >= program.slots.size() ||
                    program.slots[static_cast<std::size_t>(array.attribute)] != 0;
        }
        if (reads) {
            RejectBuffer(name, address, static_cast<std::size_t>(length));
            return false;
        }
    }
    return true;
}

// Largest index in a guest-side index array, or false when the array cannot be
// read. Only the legacy path (no element buffer) reaches this.
bool ScanClientIndices(HleCall& call, std::uint32_t address, int count, unsigned int type,
                       std::uint64_t* max_index) {
    const std::size_t element = IndexSize(type);
    if (element == 0 || count <= 0) {
        return false;
    }
    const std::size_t length = static_cast<std::size_t>(count) * element;
    const std::byte* indices = call.Mapped(address, length);
    if (indices == nullptr) {
        return false;
    }
    std::uint64_t largest = 0;
    for (int i = 0; i < count; ++i) {
        std::uint32_t value = 0;
        if (element == 1) {
            value = static_cast<unsigned char>(indices[i]);
        } else if (element == 2) {
            std::uint16_t half = 0;
            std::memcpy(&half, indices + static_cast<std::size_t>(i) * 2, sizeof(half));
            value = half;
        } else {
            std::memcpy(&value, indices + static_cast<std::size_t>(i) * 4, sizeof(value));
        }
        if (value > largest) {
            largest = value;
        }
    }
    *max_index = largest;
    return true;
}

// The mapping the guest means by glUnmapBuffer(target) or
// glFlushMappedBufferRange(target): the range on the buffer bound to that target
// and, when the engine unmapped without rebinding, the only range still open on
// the target. The caller holds the state mutex.
bool FindMapping(GlesState& state, unsigned int target, GlesState::Mapping* mapping,
                 std::uint64_t* owner) {
    const std::uint32_t group = ShareGroup(state);
    const auto found = state.mappings.find(BufferKey(group, BoundBuffer(target)));
    if (found != state.mappings.end()) {
        *mapping = found->second;
        *owner = found->first;
        return true;
    }
    for (const auto& entry : state.mappings) {
        if (entry.second.target == target && entry.first >> 32 == group) {
            *mapping = entry.second;
            *owner = entry.first;
            return true;
        }
    }
    return false;
}

// Reads a range of the buffer bound to target. glGetBufferSubData is not on
// every driver (this one does not export it), and mapping the same range is the
// portable way to get the bytes out; without it a guest that maps a range for
// reading gets zeros back and works on data it never wrote.
bool ReadBackRange(unsigned int target, std::intptr_t offset, std::intptr_t length, void* out) {
    const auto read_back =
        Gl<void (*)(unsigned int, std::intptr_t, std::intptr_t, void*)>("glGetBufferSubData");
    if (read_back != nullptr) {
        read_back(target, offset, length, out);
    } else {
        const auto map = Gl<void* (*)(unsigned int, std::intptr_t, std::intptr_t, unsigned int)>(
            "glMapBufferRange");
        const auto unmap = Gl<unsigned char (*)(unsigned int)>("glUnmapBuffer");
        if (map == nullptr || unmap == nullptr) {
            return false;
        }
        const auto* source =
            static_cast<const unsigned char*>(map(target, offset, length, 0x0001u /* READ */));
        if (source == nullptr) {
            return false;
        }
        std::memcpy(out, source, static_cast<std::size_t>(length));
        unmap(target);
    }
    // The read is the container's own call: an error it raises must not be left
    // for the guest to read as the answer to its next query.
    const auto take_error = Gl<unsigned int (*)(void)>("glGetError");
    if (take_error != nullptr) {
        take_error();
    }
    return true;
}

// The staging cell of a mapped range reaches the driver through glBufferSubData,
// which writes into the buffer bound to the target at that moment. The engine may
// have rebound the target since it mapped, so the binding is set to the mapped
// buffer for the duration of the upload and put back afterwards.
void UploadMappedRange(HleRegistry& registry, const std::shared_ptr<GlesState>& state,
                       unsigned int target, const GlesState::Mapping& mapping,
                       std::intptr_t offset, std::intptr_t length) {
    if (!mapping.writable || mapping.cell == 0 || length <= 0 || offset < 0) {
        return;
    }
    if (offset >= mapping.length) {
        return;
    }
    if (offset + length > mapping.length) {
        length = mapping.length - offset;
    }
    const auto upload =
        Gl<void (*)(unsigned int, std::intptr_t, std::intptr_t, const void*)>("glBufferSubData");
    if (upload == nullptr) {
        return;
    }
    const auto* bytes = static_cast<const std::byte*>(registry.Arena().Ptr(mapping.cell));
    if (bytes == nullptr) {
        return;
    }
    const std::uint32_t current = BoundBuffer(target);
    const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    const bool rebind = bind != nullptr && mapping.buffer != 0 && current != mapping.buffer;
    if (rebind) {
        bind(target, mapping.buffer);
    }
    upload(target, mapping.offset + offset, length, bytes + offset);
    // An index written through the pointer bounds a draw like an uploaded one.
    UpdateIndexMax(state, target, static_cast<std::size_t>(length), false, bytes + offset);
    UpdateElementData(state, target, static_cast<std::size_t>(mapping.offset + offset),
                      static_cast<std::size_t>(length), false, bytes + offset);
    if (rebind) {
        bind(target, current);
    }
}

// The pixels argument of an upload call in the form the driver takes it. A bound
// GL_PIXEL_UNPACK_BUFFER makes the argument an offset into that buffer, so no
// guest memory is involved; otherwise the guest range is checked and, when it is
// not entirely mapped, served from a staging copy instead of being dropped.
class UploadPixels {
public:
    UploadPixels(HleRegistry& registry, HleCall& call,
                 const std::shared_ptr<GlesState>& state, std::uint32_t address,
                 std::size_t length, const char* name) {
        if (BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */) != 0) {
            bytes_ = reinterpret_cast<void*>(static_cast<std::uintptr_t>(address));
            ok_ = true;
            return;
        }
        staged_ = std::make_unique<StagedRead>(registry, call, address, length);
        if (!staged_->ok()) {
            RejectBuffer(name, address, length);
            return;
        }
        bytes_ = staged_->bytes();
        ok_ = true;
    }

    void* bytes() const { return bytes_; }
    bool ok() const { return ok_; }
    // False when a pixel unpack buffer was bound: the address is then an offset
    // inside the buffer object, not a pointer into guest memory, and only GL may
    // read it. Code that needs the bytes on the CPU has to refuse such a call.
    bool cpu() const { return staged_ != nullptr; }

private:
    std::unique_ptr<StagedRead> staged_;
    void* bytes_ = nullptr;
    bool ok_ = false;
};

// A texture this container decoded is one tightly packed array of RGBA rows.
// A plain glTexImage2D/glTexSubImage2D does not read it that way: it honours
// whatever unpack state the guest left behind -- alignment, row length, the
// skip values, and on ES 3 the pixel unpack buffer -- none of which applied to
// the compressed call that produced these pixels. Each parameter the guest
// actually changed is reset for the upload and put back afterwards; the ones it
// never touched are never sent to the driver, so an ES 2 context is not handed
// a name it would reject.
class TightUnpack {
public:
    explicit TightUnpack(const std::shared_ptr<GlesState>& state) {
        // The store is owned by GlesState and is written by glPixelStorei from
        // whichever thread the guest runs it on: read it under the same lock
        // that handler takes, once, and work from the snapshot.
        // UnpackStoreLocked() expects that lock to be held.
        {
            const std::lock_guard lock(state->mutex);
            saved_ = UnpackStoreLocked(*state);
        }
        buffer_ = BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */);
        // The same library question as the upload below: on a GLES 1.x context
        // the entry points live in libGLESv1_CM, and a driver that does not
        // export them elsewhere would leave the unpack state set -- with
        // GL_UNPACK_ALIGNMENT at 8 an odd-width RGBA row reads wrong.
        const bool legacy = CurrentContextVersion() == 1;
        store_ = legacy ? Gl1<void (*)(unsigned int, int)>("glPixelStorei")
                        : Gl<void (*)(unsigned int, int)>("glPixelStorei");
        bind_ = legacy ? Gl1<void (*)(unsigned int, unsigned int)>("glBindBuffer")
                       : Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
        if (store_ == nullptr) {
            return;
        }
        if (saved_.alignment != 1) {
            store_(0x0cf5 /* GL_UNPACK_ALIGNMENT */, 1);
        }
        if (saved_.row_length != 0) {
            store_(0x0cf2 /* GL_UNPACK_ROW_LENGTH */, 0);
        }
        if (saved_.skip_rows != 0) {
            store_(0x0cf3 /* GL_UNPACK_SKIP_ROWS */, 0);
        }
        if (saved_.skip_pixels != 0) {
            store_(0x0cf4 /* GL_UNPACK_SKIP_PIXELS */, 0);
        }
        if (saved_.image_height != 0) {
            store_(0x806e /* GL_UNPACK_IMAGE_HEIGHT */, 0);
        }
        if (saved_.skip_images != 0) {
            store_(0x806d /* GL_UNPACK_SKIP_IMAGES */, 0);
        }
        if (buffer_ != 0 && bind_ != nullptr) {
            bind_(0x88ec /* GL_PIXEL_UNPACK_BUFFER */, 0);
        }
    }
    TightUnpack(const TightUnpack&) = delete;
    TightUnpack& operator=(const TightUnpack&) = delete;
    ~TightUnpack() {
        if (store_ == nullptr) {
            return;
        }
        if (saved_.alignment != 1) {
            store_(0x0cf5, saved_.alignment);
        }
        if (saved_.row_length != 0) {
            store_(0x0cf2, saved_.row_length);
        }
        if (saved_.skip_rows != 0) {
            store_(0x0cf3, saved_.skip_rows);
        }
        if (saved_.skip_pixels != 0) {
            store_(0x0cf4, saved_.skip_pixels);
        }
        if (saved_.image_height != 0) {
            store_(0x806e, saved_.image_height);
        }
        if (saved_.skip_images != 0) {
            store_(0x806d, saved_.skip_images);
        }
        if (buffer_ != 0 && bind_ != nullptr) {
            bind_(0x88ec, buffer_);
        }
    }

private:
    PixelStore saved_;
    std::uint32_t buffer_ = 0;
    void (*store_)(unsigned int, int) = nullptr;
    void (*bind_)(unsigned int, unsigned int) = nullptr;
};

// Copies `text` into a guest cell and returns its address. The cell is reused as
// long as the text does not change: the guest keeps the pointer, so it has to
// stay valid and identical between calls.
std::uint32_t StringCellAddress(HleRegistry& registry, StringCell& cell,
                                const std::string& text) {
    if (cell.address == 0 || cell.text != text) {
        if (cell.address != 0) {
            registry.ReleaseData(cell.address);
        }
        cell.text = text;
        cell.address = registry.AllocateData(static_cast<std::uint32_t>(text.size() + 1));
        if (cell.address == 0) {
            return 0;
        }
        std::memcpy(registry.Arena().Ptr(cell.address), text.c_str(), text.size() + 1);
    }
    return cell.address;
}

// The capability answer. Whatever the driver lists is what the guest is told:
// on a real device the extension string is the driver's own, and a container
// that edits it downward claims the GPU cannot do things it can. Both Modern
// Combat 4 failures came from that editing -- a missing NPOT name made the
// engine demand square textures, a missing texture-type name made it refuse a
// texture it had just asked for -- and every such name is a bug waiting for the
// next archive. So the driver's list passes through untouched, and only names
// the container cannot honour (or whose API is not the one the guest is talking
// to) are withheld.
//
// On top of it stand the names an archive of this era asks for after the
// functionality became core: `core_version` is the context version whose core
// API already contains what the extension promised, and the tokens are the same
// numbers in both worlds (GL_DEPTH24_STENCIL8_OES == GL_DEPTH24_STENCIL8), so
// reporting the name is enough. Without it on an ES 3 context an engine builds
// a depth-only renderbuffer and attaches it at the stencil point: every draw
// fails with GL_INVALID_FRAMEBUFFER_OPERATION and the window presents pure
// black while all counters look healthy.
struct SafeExtension {
    const char* name;
    int core_version;
};

// Functionality that is core from `core_version` on, spelled the way archives
// of this era ask for it. Reported on that version whether or not the driver
// repeats the old name; below it the driver's own list decides.
constexpr SafeExtension kCoreExtensions[] = {
    {"GL_OES_packed_depth_stencil", 3},
    {"GL_OES_depth24", 3},
    {"GL_OES_rgb8_rgba8", 3},
    {"GL_OES_fbo_render_mipmap", 3},
    {"GL_OES_standard_derivatives", 3},
    {"GL_OES_stencil8", 3},
    {"GL_OES_texture_npot", 3},
    {"GL_IMG_texture_npot", 3},
    {"GL_OES_texture_3D", 3},
    {"GL_OES_depth_texture", 3},
    {"GL_OES_texture_float", 3},
    {"GL_OES_texture_half_float", 3},
    {"GL_OES_element_index_uint", 3},
    {"GL_OES_vertex_half_float", 3},
};

// A name the guest must not hear, and the highest context version it is hidden
// on (`max_version` 0 = everywhere it would otherwise appear).
struct WithheldExtension {
    const char* name;
    int max_version;
};

constexpr WithheldExtension kWithheldExtensions[] = {
    // An EGLImage is an opaque handle from the guest's EGL; the container
    // translates buffers and textures, not images, so these entry points are
    // not there to call.
    {"GL_OES_EGL_image", 0},
    {"GL_OES_EGL_image_external", 0},
    {"GL_OES_EGL_image_external_essl3", 0},
    {"GL_OES_EGL_sync", 0},
    // Promises a context that survives a reset and a reset that reports itself;
    // the container models neither.
    {"GL_EXT_robustness", 0},
    {"GL_KHR_robustness", 0},
    // The OES entry points are reachable only through libGLESv1_CM, so a guest
    // on ES 2 or 3 that believes the name calls a function that is not there.
    // The functionality is core from ES 2 on, so nothing is lost.
    {"GL_OES_framebuffer_object", 1},
    // DXT assets are decoded only for an archive that is built for them (see
    // g_s3tc_textures); for the others, hiding the capability lets engines
    // select the PVRTC/ETC1 assets this container serves instead of
    // requesting a cooked directory the archive may not carry.
    {"GL_EXT_texture_compression_s3tc", 0},
    {"GL_EXT_texture_compression_s3tc_srgb", 0},
    {"GL_EXT_texture_compression_dxt1", 0},
    {"GL_ANGLE_texture_compression_dxt3", 0},
    {"GL_ANGLE_texture_compression_dxt5", 0},
};

// ETC1 (GL_ETC1_RGB8_OES). The container decodes it instead of forwarding it,
// which is what makes the advertised name true on a driver that has no ETC1 of
// its own: old games ship ETC1 pages and a newer GPU need not accept them.
constexpr unsigned kEtc1Rgb8Oes = 0x8d64;

// The decoded pages are uploaded as RGBA, and a driver refuses those in storage
// of a compressed format: the storage has to be RGBA too.
unsigned StorageFormat(unsigned format) {
    const bool decoded =
        format == kEtc1Rgb8Oes || IsPvrtcFormat(format) || IsDecodedS3tcFormat(format);
    return decoded ? 0x8058 /* GL_RGBA8 */ : format;
}

bool IsCoreStorageTarget2D(unsigned target) {
    return target == 0x0de1 /* GL_TEXTURE_2D */ || target == 0x8513 /* GL_TEXTURE_CUBE_MAP */;
}

bool IsCoreStorageTarget3D(unsigned target) {
    return target == 0x806f /* GL_TEXTURE_3D */ || target == 0x8c1a /* GL_TEXTURE_2D_ARRAY */;
}

// Sized formats ES 3 accepts from glTexStorage; EXT-only alpha/luminance stay out.
bool IsCoreStorageFormat(unsigned format) {
    switch (format) {
        case 0x8051: case 0x8c41: case 0x8d62: case 0x8f96:  // RGB8, SRGB8, RGB565
        case 0x8c3a: case 0x8c3d: case 0x881b: case 0x8815:  // RGB floats
        case 0x8d7d: case 0x8d8f: case 0x8d77: case 0x8d89:
        case 0x8d71: case 0x8d83: case 0x8058: case 0x8c43:  // RGBA8, SRGB8_ALPHA8
        case 0x8f97: case 0x8057: case 0x8056: case 0x8059:  // RGBA snorm/packed/10_2
        case 0x881a: case 0x8814: case 0x8d7c: case 0x8d8e:  // RGBA floats/integers
        case 0x906f: case 0x8d76: case 0x8d88: case 0x8d70:
        case 0x8d82: case 0x8229: case 0x8f94: case 0x822d:  // R8, R floats
        case 0x822e: case 0x8232: case 0x8231: case 0x8234:
        case 0x8233: case 0x8236: case 0x8235: case 0x822b:  // RG8, RG floats
        case 0x8f95: case 0x822f: case 0x8230: case 0x8238:
        case 0x8237: case 0x823a: case 0x8239: case 0x823c:
        case 0x823b: case 0x81a5: case 0x81a6: case 0x8cac:  // depth formats
        case 0x88f0: case 0x8cad:                            // packed depth/stencil
            return true;
        default:
            return format >= 0x9270 && format <= 0x9279;  // ETC2/EAC core formats
    }
}

// Four modifiers per table: the two index bits are magnitude and sign, so each
// table holds +small, +large, -small, -large. A two-value table was both short
// by half and had no negative arm at all, which turned every block into a
// brightened copy of its base color.
constexpr int kEtc1Modifiers[8][4] = {
    {2, 8, -2, -8},       {5, 17, -5, -17},     {9, 29, -9, -29},
    {13, 42, -13, -42},   {18, 60, -18, -60},   {24, 80, -24, -80},
    {33, 106, -33, -106}, {47, 183, -47, -183},
};

// One ETC1 page decodes into RGBA, four bytes per pixel, so the size the guest
// may ask for is bounded by memory, not by taste: 4096x4096 is already 64 MiB.
// Past this the page is refused and reported, never dropped silently.
constexpr std::size_t kEtc1MaxBytes = 64u << 20;

// The largest side the decoder accepts: the driver's own GL_MAX_TEXTURE_SIZE,
// bounded by the allocation budget above. Querying it keeps the answer
// consistent with what the guest was told about the device, instead of a
// constant that quietly disagrees with the advertised limit. 4096 when the
// driver cannot say, which every GPU this container runs on exceeds.
int Etc1MaxDimension() {
    // Per context, like the extension list: two contexts of different versions
    // can report different GL_MAX_TEXTURE_SIZE, and a limit computed once per
    // process would hand the second one the first one's answer.
    const int version = CurrentContextVersion();
    void* const context = CurrentEglContext();
    static std::mutex cache_mutex;
    static void* cached_context = nullptr;
    static int cached_version = -1;
    static int cached_limit = 0;
    const std::lock_guard lock(cache_mutex);
    if (context != nullptr && context == cached_context && version == cached_version) {
        return cached_limit;
    }
    int max = 4096;
    const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    int reported = 0;
    if (get_integer != nullptr) {
        get_integer(0x0d33 /* GL_MAX_TEXTURE_SIZE */, &reported);
    }
    if (reported >= 64) {
        max = reported;
    }
    while (max > 64 && static_cast<std::size_t>(max) * static_cast<std::size_t>(max) * 4u >
                           kEtc1MaxBytes) {
        max /= 2;
    }
    if (context != nullptr) {
        cached_context = context;
        cached_version = version;
        cached_limit = max;
    }
    return max;
}

int ClampByte(int value) {
    return value < 0 ? 0 : (value > 255 ? 255 : value);
}

// Differential channels are 5 bits wide; the top three are replicated into the
// low ones so that the full scale reaches 255, the same way a 4-bit channel is
// scaled by 17.
int ExpandEtc1FiveBit(int value) {
    return (value << 3) | (value >> 2);
}

// One 64-bit ETC1 block into a 4x4 RGBA8888 tile of 64 bytes. From the most
// significant byte the layout is: the three color pairs, then the two table
// codewords with the differential and flip flags, then the 32-bit index map.
// The index of a pixel is bit x*4+y of the low 16-bit plane (index bit 0) and of
// the plane at +16 (index bit 1) -- column-major, not row-major.
void DecodeEtc1Block(std::uint64_t block, unsigned char* out) {
    const bool differential = ((block >> 33) & 1u) != 0;
    const bool flip = ((block >> 32) & 1u) != 0;
    const int table1 = static_cast<int>((block >> 37) & 7u);
    const int table2 = static_cast<int>((block >> 34) & 7u);
    int palette1[3];
    int palette2[3];
    if (differential) {
        // Five-bit base plus a signed three-bit delta for the second palette.
        for (int c = 0; c < 3; ++c) {
            const int shift = 59 - c * 8;
            const int base = static_cast<int>((block >> shift) & 0x1fu);
            const int raw = static_cast<int>((block >> (shift - 3)) & 7u);
            const int delta = (raw & 4) != 0 ? raw - 8 : raw;  // sign-extend 3 bits
            const int other = base + delta;
            palette1[c] = ExpandEtc1FiveBit(base);
            palette2[c] = ExpandEtc1FiveBit(other < 0 ? 0 : (other > 31 ? 31 : other));
        }
    } else {
        for (int c = 0; c < 3; ++c) {
            const int shift = 60 - c * 8;
            palette1[c] = static_cast<int>((block >> shift) & 0xfu) * 17;
            palette2[c] = static_cast<int>((block >> (shift - 4)) & 0xfu) * 17;
        }
    }
    const auto* mods1 = kEtc1Modifiers[table1];
    const auto* mods2 = kEtc1Modifiers[table2];
    const std::uint32_t indices = static_cast<std::uint32_t>(block & 0xffffffffu);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const int bit = x * 4 + y;
            const unsigned index = ((indices >> (16 + bit)) & 1u) * 2u | ((indices >> bit) & 1u);
            const bool second = flip ? (y >= 2) : (x >= 2);
            const int* base = second ? palette2 : palette1;
            const int modifier = (second ? mods2 : mods1)[index];
            unsigned char* pixel = out + static_cast<std::size_t>(y * 4 + x) * 4;
            pixel[0] = static_cast<unsigned char>(ClampByte(base[0] + modifier));
            pixel[1] = static_cast<unsigned char>(ClampByte(base[1] + modifier));
            pixel[2] = static_cast<unsigned char>(ClampByte(base[2] + modifier));
            pixel[3] = 255;
        }
    }
}

// Decodes a whole ETC1 image into a tightly packed RGBA8888 buffer, `width*4`
// bytes per row. The last block column and row may cover pixels the image does
// not have: those are dropped here rather than left in the buffer, because the
// upload passes `width` and `height` and the driver then reads rows of exactly
// `width*4` bytes -- a block-aligned stride would shear every row.
std::vector<unsigned char> DecodeEtc1(const void* data, std::size_t size, int width, int height) {
    std::vector<unsigned char> out;
    if (data == nullptr || width <= 0 || height <= 0) {
        return out;
    }
    const int limit = Etc1MaxDimension();
    if (width > limit || height > limit) {
        // The guest chose this size from the GL_MAX_TEXTURE_SIZE it was given,
        // so a refusal here is the container's limit, not a broken request. Say
        // so once: the texture is lost either way, and a lost texture with no
        // line explaining it is what took days to find the last time.
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            ARMBAT_LOG_WARN("Armbat",
                            "gles: ETC1 %dx%d refused, this container decodes up to %d",
                            width, height, limit);
        }
        return out;
    }
    const int blocks_x = (width + 3) / 4;
    const int blocks_y = (height + 3) / 4;
    const std::size_t blocks = static_cast<std::size_t>(blocks_x) * static_cast<std::size_t>(blocks_y);
    if (size < blocks * 8) {  // the guest buffer must hold every block we read
        return out;
    }
    out.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4, 255);
    const auto* bytes = static_cast<const unsigned char*>(data);
    unsigned char tile[64];
    for (int by = 0; by < blocks_y; ++by) {
        for (int bx = 0; bx < blocks_x; ++bx) {
            std::uint64_t block = 0;
            const std::size_t at = (static_cast<std::size_t>(by) * blocks_x + bx) * 8;
            for (int i = 0; i < 8; ++i) {
                block = (block << 8) | bytes[at + i];
            }
            DecodeEtc1Block(block, tile);
            const int columns = (bx * 4 + 4 <= width) ? 4 : width - bx * 4;
            for (int y = 0; y < 4; ++y) {
                const int row = by * 4 + y;
                if (row >= height || columns <= 0) {
                    break;
                }
                std::memcpy(out.data() + (static_cast<std::size_t>(row) * width + bx * 4) * 4,
                            tile + y * 16, static_cast<std::size_t>(columns) * 4);
            }
        }
    }
    return out;
}

// PVRTC pages are decoded in software for the same reason as ETC1: drivers on
// this class of device advertise S3TC/ETC1 but rarely PVRTC, while old engines
// ship PVRTC-only asset sets. RGB variants force the decoded alpha opaque.
std::vector<unsigned char> DecodePvrtcTexture(const void* data, std::size_t size, int width,
                                              int height, unsigned format) {
    std::vector<unsigned char> out;
    if (!IsPvrtcFormat(format) || data == nullptr || width <= 0 || height <= 0) {
        return out;
    }
    const bool two_bit = format == kPvrtcRgb2Format || format == kPvrtcRgba2Format;
    const bool has_alpha = format == kPvrtcRgba4Format || format == kPvrtcRgba2Format;
    const int limit = Etc1MaxDimension();
    if (width > limit || height > limit) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            ARMBAT_LOG_WARN("Armbat",
                            "gles: PVRTC %dx%d refused, this container decodes up to %d", width,
                            height, limit);
        }
        return out;
    }
    if (!DecodePvrtc(data, size, width, height, two_bit, has_alpha, out)) {
        static std::atomic<bool> invalid_reported{false};
        if (!invalid_reported.exchange(true)) {
            ARMBAT_LOG_WARN("Armbat",
                            "gles: PVRTC %dx%d upload rejected (size=%zu, format=0x%x)", width,
                            height, size, format);
        }
        out.clear();
    }
    return out;
}

std::vector<unsigned char> DecodeS3tcTexture(const void* data, std::size_t size, int width,
                                             int height, unsigned format) {
    std::vector<unsigned char> out;
    const int limit = Etc1MaxDimension();
    if (width > limit || height > limit ||
        !DecodeS3tc(data, size, width, height, static_cast<S3tcFormat>(format - 0x83f0), out)) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
            ARMBAT_LOG_WARN("Armbat", "gles: S3TC %dx%d upload rejected (size=%zu, format=0x%x)",
                            width, height, size, format);
        }
    }
    return out;
}

// The driver's extension list, read the way the current context allows. An ES 3
// context keeps glGetString(GL_EXTENSIONS) valid; glGetStringi is an additional
// indexed way to enumerate the same list, so on ES 3 the indexed path is tried
// first and the single string is the fallback when it yields nothing. Before
// ES 3 that indexed path must not run at all: GL_NUM_EXTENSIONS is not a valid
// glGetIntegerv pname there, the call would fail and leave GL_INVALID_ENUM
// behind, and the guest reads that error as the failure of whatever it checks
// next. A GLES 1.x context answers only through libGLESv1_CM -- its entry points
// are a different library and a different surface -- so the resolver follows the
// context version, the same way the glGetString handler does.
std::vector<std::string> DriverExtensions() {
    std::vector<std::string> out;
    const int version = CurrentContextVersion();
    const bool legacy = version == 1;
    const auto get_string =
        legacy ? Gl1<const unsigned char* (*)(unsigned int)>("glGetString")
               : Gl<const unsigned char* (*)(unsigned int)>("glGetString");
    const auto get_string_i =
        legacy ? nullptr
               : Gl<const unsigned char* (*)(unsigned int, unsigned int)>("glGetStringi");
    const auto get_integer =
        legacy ? nullptr : Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    if (get_string_i != nullptr && get_integer != nullptr && version >= 3) {
        int count = 0;
        get_integer(0x821d, &count);  // GL_NUM_EXTENSIONS
        if (count > 0 && count < 4096) {
            for (int i = 0; i < count; ++i) {
                const unsigned char* name = get_string_i(0x1f03, i);
                if (name != nullptr) {
                    out.emplace_back(reinterpret_cast<const char*>(name));
                }
            }
        }
    }
    if (out.empty() && get_string != nullptr) {
        const unsigned char* all = get_string(0x1f03);
        if (all != nullptr) {
            const char* text = reinterpret_cast<const char*>(all);
            const std::size_t length = std::strlen(text);
            std::size_t at = 0;
            while (at < length) {
                std::size_t end = at;
                while (end < length && text[end] != ' ') {
                    ++end;
                }
                if (end > at) {
                    out.emplace_back(text + at, end - at);
                }
                at = end + 1;
            }
        }
    }
    return out;
}

// Whether the current host context really supports an extension.
bool DriverHasExtension(const char* name) {
    const int version = CurrentContextVersion();
    void* const context = CurrentEglContext();
    const std::uint64_t generation = image::ContextGeneration();
    static std::mutex cache_mutex;
    static void* cached_context = nullptr;
    static int cached_version = -1;
    static std::uint64_t cached_generation = 0;
    static std::vector<std::string> cached;
    {
        const std::lock_guard lock(cache_mutex);
        if (context != nullptr && context == cached_context && version == cached_version &&
            generation == cached_generation) {
            return std::find(cached.begin(), cached.end(), name) != cached.end();
        }
    }
    std::vector<std::string> driver = DriverExtensions();
    const bool found = std::find(driver.begin(), driver.end(), name) != driver.end();
    if (context != nullptr) {
        const std::lock_guard lock(cache_mutex);
        cached_context = context;
        cached_version = version;
        cached_generation = generation;
        cached = std::move(driver);
    }
    return found;
}

bool HasTextureStorage3DExtension() {
    if (!DriverHasExtension("GL_EXT_texture_storage")) {
        return false;
    }
    return DriverContextVersion() >= 3 || DriverHasExtension("GL_OES_texture_3D");
}

// What the container tells the guest it supports: the core capabilities of the
// context version plus the extensions the driver really lists. On an ES 2.0
// context the driver lists extensions in one string; on an ES 3.0 context the
// guest enumerates them through GL_NUM_EXTENSIONS and glGetStringi, and that is
// the path Unity 5.3 takes. Answering zero there made it believe the GPU had no
// packed_depth_stencil -- and no other extension at all -- so it fell back to a
// framebuffer the driver rejects every draw against: black window, healthy
// counters.
//
// Cached per EGL context. The guest asks once per index, and re-reading the
// whole driver list on every index is quadratic traffic in the middle of
// graphics initialisation. A process may hold contexts with different versions,
// so the cache key is the context pointer, not the process.
std::vector<std::string> AdvertisedExtensions() {
    const int version = CurrentContextVersion();
    void* const context = CurrentEglContext();
    static std::mutex cache_mutex;
    static std::vector<std::string> cached;
    static void* cached_context = nullptr;
    static int cached_version = -1;
    {
        const std::lock_guard lock(cache_mutex);
        if (context != nullptr && context == cached_context && version == cached_version &&
            !cached.empty()) {
            return cached;
        }
    }
    const std::vector<std::string> driver = DriverExtensions();
    std::vector<std::string> out;
    const auto listed = [](const std::vector<std::string>& list, const char* name) {
        for (const std::string& have : list) {
            if (have == name) {
                return true;
            }
        }
        return false;
    };
    const auto withheld = [version](const char* name) {
        for (const WithheldExtension& entry : kWithheldExtensions) {
            if (std::strcmp(entry.name, name) != 0) {
                continue;
            }
            return entry.max_version == 0 || version <= entry.max_version;
        }
        return false;
    };
    // The driver's own list, minus what the container cannot honour. A device
    // that has it says so; a device that lacks it says nothing.
    for (const std::string& name : driver) {
        if (!withheld(name.c_str())) {
            out.emplace_back(name);
        }
    }
    // Plus what the context version itself guarantees, spelled the old way.
    for (const SafeExtension& entry : kCoreExtensions) {
        if (version < entry.core_version) {
            continue;
        }
        if (withheld(entry.name) || listed(out, entry.name)) {
            continue;
        }
        out.emplace_back(entry.name);
    }
    // ETC1 is decoded by the container itself, so it does not depend on the
    // driver at all. An engine that cannot see it picks no compressed page and
    // waits for artwork nobody will upload -- silently, with healthy counters.
    bool has_etc1 = false;
    for (const std::string& name : out) {
        if (name == "GL_OES_compressed_ETC1_RGB8_texture") {
            has_etc1 = true;
            break;
        }
    }
    if (!has_etc1) {
        // The extended path serves ETC1 in software on any driver, and the list
        // above always carries the matching format, so the claim is true here.
        // Forced only when the compressed-format list can carry the format too:
        // a guest that cross-checks the two answers must not find the extension
        // without a matching entry, which is the same silent skip again.
        out.emplace_back("GL_OES_compressed_ETC1_RGB8_texture");
    }
    // PVRTC has the same software-decoded guarantee, and the format list above
    // always carries the four matching formats.
    bool has_pvrtc = false;
    for (const std::string& name : out) {
        if (name == "GL_IMG_texture_compression_pvrtc") {
            has_pvrtc = true;
            break;
        }
    }
    if (!has_pvrtc) {
        out.emplace_back("GL_IMG_texture_compression_pvrtc");
    }
    if (g_s3tc_textures.load(std::memory_order_relaxed)) {
        out.emplace_back("GL_EXT_texture_compression_s3tc");
    }
    {
        const std::lock_guard lock(cache_mutex);
        cached = out;
        cached_context = context;
        cached_version = version;
    }
    // One line at startup: the guest's whole capability answer, which is what
    // decides whether a compressed page is ever requested. The second line
    // lists what the driver really offers but the allow-list above hides. An
    // engine never complains about a capability it cannot see: it silently
    // takes another path, and the only visible symptom is a screen that waits
    // forever for content that will never be produced. Both lines exist so that
    // a missing name is visible in the first seconds of a log instead of after
    // days of tracing.
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true)) {
        std::string all;
        for (const std::string& name : out) {
            all += name;
            all += ' ';
        }
        ARMBAT_LOG_INFO("Armbat", "gles: advertising %u of %u driver extensions: %s",
                        static_cast<unsigned>(out.size()),
                        static_cast<unsigned>(driver.size()), all.c_str());
        std::string hidden;
        unsigned hidden_count = 0;
        for (const std::string& name : driver) {
            bool advertised = false;
            for (const std::string& shown : out) {
                if (shown == name) {
                    advertised = true;
                    break;
                }
            }
            if (advertised) {
                continue;
            }
            ++hidden_count;
            if (hidden_count <= 48) {
                hidden += name;
                hidden += ' ';
            }
        }
        if (hidden_count != 0) {
            ARMBAT_LOG_INFO("Armbat", "gles: hidden from the guest (%u): %s%s", hidden_count,
                            hidden.c_str(), hidden_count > 48 ? "..." : "");
        }
    }
    return out;
}

// Mechanical handlers, generated by tools/gen_gles.py from the NDK's own GLES
// headers. Included inside the anonymous namespace so Gl<>/FloatArg stay
// private to this file, and so the generated function gets internal linkage.
#include "generated/guest_gles_auto.inc"

// ---- uniform precision across the two stages -------------------------------
//
// GLSL ES 1.00 section 4.3.4: uniforms with the same name must match in type and
// precision across the shaders linked into one program. The drivers of the era
// this container exists for did not enforce it, so an archive can ship a pair
// that disagrees: N.O.V.A. 3 declares `uniform highp float WaveTime` in a vertex
// shader and `lowp` in the fragment one, a current Mali compiler refuses the
// link ("L0001 The fragment floating-point variable WaveTime does not match the
// vertex variable WaveTime"), and the effect it drives never renders.
//
// Only a link the driver refused is touched, so a driver that accepts such a
// pair links it exactly as shipped. Sources are read back from the driver,
// which holds them for as long as the shader exists, including one deleted
// while still attached.

// One `uniform <precision> <type> <name>;` the scanner understood, and where the
// precision word sits so it can be replaced in place.
struct UniformDecl {
    std::string name;
    int rank = 0;
    std::size_t precision_at = 0;
    std::size_t precision_len = 0;
};

// lowp < mediump < highp; 0 means no qualifier, which is left alone: its meaning
// depends on the stage's default precision, and changing one is not a local edit.
int PrecisionRank(std::string_view word) {
    if (word == "lowp") { return 1; }
    if (word == "mediump") { return 2; }
    if (word == "highp") { return 3; }
    return 0;
}

const char* PrecisionName(int rank) {
    return rank == 1 ? "lowp" : rank == 2 ? "mediump" : "highp";
}

bool IdentifierChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// The GLSL ES 1.00 whitespace set, section 3.1.
bool SpaceChar(char c) {
    return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r' || c == '\n';
}

// highp is optional in the fragment language (GLSL ES 1.00 section 4.5.4), and
// a driver without it reports the fragment highp float format as precision 0.
// First read after a failed link, so a context is current.
int FragmentHighestRank() {
    static const int rank = [] {
        const auto query =
            Gl<void (*)(unsigned int, unsigned int, int*, int*)>("glGetShaderPrecisionFormat");
        int range[2] = {};
        int precision = 0;
        if (query != nullptr) {
            query(0x8b30 /* GL_FRAGMENT_SHADER */, 0x8df2 /* GL_HIGH_FLOAT */, range, &precision);
        }
        return precision > 0 ? 3 : 2;
    }();
    return rank;
}

// Declarations with an explicit precision qualifier and a single name.
// Deliberately narrow: a declaration this does not recognise stays as it was.
std::vector<UniformDecl> ScanUniforms(const std::string& source) {
    // Comments are blanked in place, so offsets into `code` address `source`
    // and a commented-out declaration cannot invent a disagreement.
    std::string code = source;
    std::size_t i = 0;
    while (i + 1 < code.size()) {
        std::size_t end = 0;
        if (code[i] == '/' && code[i + 1] == '/') {
            end = std::min(code.find('\n', i), code.size());
        } else if (code[i] == '/' && code[i + 1] == '*') {
            const std::size_t close = code.find("*/", i + 2);
            end = close == std::string::npos ? code.size() : close + 2;
        } else {
            ++i;
            continue;
        }
        for (; i < end; ++i) {
            if (code[i] != '\n') { code[i] = ' '; }
        }
    }

    const auto skip_space = [&code](std::size_t at) {
        while (at < code.size() && SpaceChar(code[at])) { ++at; }
        return at;
    };
    const auto word_at = [&code](std::size_t at) {
        std::size_t end = at;
        while (end < code.size() && IdentifierChar(code[end])) { ++end; }
        return std::string_view(code).substr(at, end - at);
    };
    std::vector<UniformDecl> found;
    std::size_t at = 0;
    while ((at = code.find("uniform", at)) != std::string::npos) {
        const std::size_t keyword = at;
        at += 7;
        if ((keyword > 0 && IdentifierChar(code[keyword - 1])) ||
            (at < code.size() && IdentifierChar(code[at]))) {
            continue;  // part of a longer identifier
        }
        std::size_t next = skip_space(at);
        const std::string_view precision = word_at(next);
        const int rank = PrecisionRank(precision);
        if (rank == 0) {
            continue;
        }
        const std::size_t precision_at = next;
        next = skip_space(next + precision.size());
        const std::string_view type = word_at(next);
        next = skip_space(next + type.size());
        const std::string_view name = word_at(next);
        if (type.empty() || name.empty()) {
            continue;
        }
        // `uniform lowp float a, b;` gives both names one qualifier, so it
        // cannot be rewritten for one of them.
        const std::size_t end = code.find(';', next);
        if (end == std::string::npos || code.find(',', next) < end) {
            continue;
        }
        found.push_back(UniformDecl{std::string(name), rank, precision_at, precision.size()});
    }
    return found;
}

// Gives each named uniform its wanted precision, back to front so the offsets
// the scan took stay valid.
std::string MatchPrecision(std::string source, const std::vector<UniformDecl>& decls,
                           const std::unordered_map<std::string, int>& wanted) {
    for (auto it = decls.rbegin(); it != decls.rend(); ++it) {
        const auto found = wanted.find(it->name);
        if (found != wanted.end() && found->second != it->rank) {
            source.replace(it->precision_at, it->precision_len, PrecisionName(found->second));
        }
    }
    return source;
}

}  // namespace

void QueueHostGlError(unsigned error) {
    if (g_gles_state == nullptr) {
        return;
    }
    PushGlError(g_gles_state->pending_error, error);
}

void SetGuestS3tcTextures(bool declared) {
    g_s3tc_textures.store(declared, std::memory_order_relaxed);
}

// Defined outside the anonymous namespace: the watchdog reads it through the
// header, so the symbol has to stay external.
std::uint64_t GraphicsRejectedBuffers() {
    return g_rejected_buffers.load(std::memory_order_relaxed);
}

bool CurrentContextIsEs3() {
    static const auto function = Gl<const unsigned char* (*)(unsigned int)>("glGetString");
    const auto* version = function != nullptr
                              ? reinterpret_cast<const char*>(function(0x1f02 /* GL_VERSION */))
                              : nullptr;
    return version != nullptr && std::strncmp(version, "OpenGL ES 3", 11) == 0;
}

// Runs after every link and costs one status query when it succeeded. When the
// driver refused it and the attached shaders declare one uniform at different
// precisions, declares it at the highest of them the fragment stage supports and
// links again. Either way the shaders end with the guest's source, and a program
// that still does not link ends with the guest's own link, so nothing changes
// outside this bug.
void MatchUniformPrecision(unsigned int program, void (*link)(unsigned int)) {
    static const auto get_program =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetProgramiv");
    static const auto get_shader = Gl<void (*)(unsigned int, unsigned int, int*)>("glGetShaderiv");
    static const auto get_attached =
        Gl<void (*)(unsigned int, int, int*, unsigned int*)>("glGetAttachedShaders");
    static const auto get_source =
        Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderSource");
    static const auto set_source =
        Gl<void (*)(unsigned int, int, const char* const*, const int*)>("glShaderSource");
    static const auto compile = Gl<void (*)(unsigned int)>("glCompileShader");
    if (get_program == nullptr || get_shader == nullptr || get_attached == nullptr ||
        get_source == nullptr || set_source == nullptr || compile == nullptr) {
        return;
    }
    // Stays 1 when the query writes nothing: no current context, or a name that
    // is not a program, which raises the same error the link already raised.
    int linked = 1;
    get_program(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
    if (linked != 0) {
        return;
    }

    struct Stage {
        unsigned int shader = 0;
        bool fragment = false;
        std::string source;
        std::vector<UniformDecl> uniforms;
    };
    unsigned int shaders[8] = {};
    int attached = 0;
    get_attached(program, 8, &attached, shaders);
    std::vector<Stage> stages;
    for (int i = 0; i < std::min(attached, 8); ++i) {
        Stage stage;
        stage.shader = shaders[i];
        int compiled = 0;
        int type = 0;
        int length = 0;
        get_shader(stage.shader, 0x8b81 /* GL_COMPILE_STATUS */, &compiled);
        get_shader(stage.shader, 0x8b4f /* GL_SHADER_TYPE */, &type);
        get_shader(stage.shader, 0x8b88 /* GL_SHADER_SOURCE_LENGTH */, &length);
        if (compiled == 0 || length <= 1) {
            return;  // the link failed for another reason, or there is no source to read
        }
        stage.source.resize(static_cast<std::size_t>(length));  // the length counts the terminator
        int written = 0;
        get_source(stage.shader, length, &written, stage.source.data());
        stage.source.resize(static_cast<std::size_t>(std::clamp(written, 0, length - 1)));
        stage.fragment = type == 0x8b30 /* GL_FRAGMENT_SHADER */;
        stage.uniforms = ScanUniforms(stage.source);
        stages.push_back(std::move(stage));
    }

    struct Usage {
        int stages = 0;
        int low = 3;
        int high = 1;
        bool fragment = false;
        bool ambiguous = false;
        std::size_t last_stage = 0;
    };
    std::unordered_map<std::string, Usage> usage;
    for (std::size_t s = 0; s < stages.size(); ++s) {
        for (const UniformDecl& decl : stages[s].uniforms) {
            Usage& use = usage[decl.name];
            if (use.stages > 0 && use.last_stage == s) {
                // Declared twice in one shader: preprocessor branches, and which
                // one the compiler took is not something this can tell.
                use.ambiguous = true;
                continue;
            }
            use.last_stage = s;
            ++use.stages;
            use.low = std::min(use.low, decl.rank);
            use.high = std::max(use.high, decl.rank);
            use.fragment = use.fragment || stages[s].fragment;
        }
    }
    std::unordered_map<std::string, int> wanted;
    for (const auto& [name, use] : usage) {
        if (use.stages > 1 && !use.ambiguous && use.low != use.high) {
            wanted[name] = use.fragment ? std::min(use.high, FragmentHighestRank()) : use.high;
        }
    }
    if (wanted.empty()) {
        return;
    }

    const auto recompile = [](const Stage& stage, const std::string& text) {
        const char* data = text.c_str();
        const int size = static_cast<int>(text.size());
        set_source(stage.shader, 1, &data, &size);
        compile(stage.shader);
        int compiled = 0;
        get_shader(stage.shader, 0x8b81 /* GL_COMPILE_STATUS */, &compiled);
        return compiled != 0;
    };
    std::vector<const Stage*> changed;
    bool compiled = true;
    for (const Stage& stage : stages) {
        const std::string text = MatchPrecision(stage.source, stage.uniforms, wanted);
        if (text != stage.source) {
            changed.push_back(&stage);
            if (!recompile(stage, text)) {
                compiled = false;
                break;
            }
        }
    }
    if (compiled) {
        link(program);
        get_program(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
    }
    // A shader can be attached to other programs too, so it gets back the source
    // the guest gave it. A program already linked keeps its executable when its
    // shaders are recompiled (GLES 2.0.25 section 2.10.3).
    for (const Stage* stage : changed) {
        recompile(*stage, stage->source);
    }
    if (linked != 0) {
        // An archive builds the same material many times over: once per uniform.
        for (const auto& [name, rank] : wanted) {
            if (LogAllowed(("gles-precision:" + name).c_str(), 1)) {
                ARMBAT_LOG_INFO("Armbat",
                                "gles: uniform %s is %s in one stage and %s in the other; "
                                "declaring it %s in both so program %u links",
                                name.c_str(), PrecisionName(usage[name].low),
                                PrecisionName(usage[name].high), PrecisionName(rank), program);
            }
        }
        return;
    }
    // Still refused: the program gets the outcome of the guest's own link back.
    if (compiled) {
        link(program);
    }
    if (LogAllowed("gles-precision-unlinked", 8)) {
        ARMBAT_LOG_WARN("Armbat",
                        "gles: matching uniform precision did not let program %u link; left "
                        "as the guest built it", program);
    }
}

std::string MissingHostExtensionCalls() {
    std::string missing;
    for (const ExtensionCall& call :
         {kGenerateMipmap, kBlendFuncSeparate, kBlendEquation, kBlendEquationSeparate}) {
        if (Gl1ExtensionSymbol(call.oes) == nullptr) {
            missing += std::string(missing.empty() ? "" : ", ") + call.oes;
        }
        if (GlSymbol(call.core) == nullptr) {
            missing += std::string(missing.empty() ? "" : ", ") + call.core;
        }
    }
    return missing;
}

void RegisterGlesFunctions(HleRegistry& registry) {
    auto state = std::make_shared<GlesState>();
    g_gles_state = state;

    // The mechanical entry points first. HleRegistry::Add replaces an existing
    // name, so the hand-written handlers below -- the ones whose pointers, 64-bit
    // values or return buffers need marshalling -- always win.
    RegisterGlesGeneratedFunctions(registry);

    // ---- strings and errors ------------------------------------------------

    registry.Add("glGetString", [&registry, state](HleCall& call) {
        // The query has to come from the library that matches the current
        // context: on a GLES 1.x context the ES2 wrapper answers for a
        // different API surface, or not at all.
        static const auto es2 = Gl<const unsigned char* (*)(unsigned int)>("glGetString");
        static const auto es1 = Gl1<const unsigned char* (*)(unsigned int)>("glGetString");
        const int context_version = CurrentContextVersion();
        const auto function = (context_version == 1 && es1 != nullptr) ? es1 : es2;
        if (function == nullptr) {
            call.Return(0);
            return;
        }
        const unsigned int name = call.Arg(0);
        const unsigned char* text = function(name);
        // GL_EXTENSIONS is answered from the container's own list below, so a
        // driver that has no single extension string (any ES 3.0 context) still
        // gives the guest an answer instead of "no extensions at all".
        if (text == nullptr && name != 0x1f03) {
            call.Return(0);
            return;
        }
        std::string value(text != nullptr ? reinterpret_cast<const char*>(text) : "");
        // The version string tells loaders what to resolve; the extension list
        // is answered from the advertised set (see below), which is the same set
        // glGetStringi enumerates and GL_NUM_EXTENSIONS counts.
        if (name == 0x1f02) {  // GL_VERSION
            // Loaders parse this string to decide which entry points to fetch,
            // so it has to describe the surface this container serves and match
            // GL_MAJOR_VERSION, GL_MINOR_VERSION and the shading language string
            // exactly. The ES 2.0 context path also answers 3.0: engines built
            // against an ES 3 driver call the 3.0 surface unconditionally
            // (Minecraft's screenshot path does exactly that with glReadBuffer),
            // and telling them 2.0 leaves those pointers null.
            //
            // A GLES 1.x context is the exception: it has no shader path, and an
            // engine told it has one takes the ES2 route and dereferences what
            // the context never provided.
            value = context_version == 1 ? "OpenGL ES-CM 1.1 (Armbat)"
                                         : "OpenGL ES 3.0 (Armbat)";
        } else if (name == 0x8b8c) {  // GL_SHADING_LANGUAGE_VERSION
            // Not a valid query on a GLES 1.x context: the driver answers
            // with an error and a null pointer, and the guest has to see the
            // same answer instead of a version it cannot use.
            if (context_version == 1) {
                call.Return(0);
                return;
            }
            // Must agree with GL_VERSION above, or an engine that reads both
            // concludes the shading language cannot express the API it was told
            // about and falls back to a path the container does not serve.
            value = "OpenGL ES GLSL ES 3.00";
        } else if (name == 0x1f03) {  // GL_EXTENSIONS
            // The same list glGetStringi enumerates and GL_NUM_EXTENSIONS
            // counts, so every query path agrees whatever the driver answers.
            value.clear();
            for (const std::string& have : AdvertisedExtensions()) {
                if (!value.empty()) {
                    value += ' ';
                }
                value += have;
            }
        }
        const std::lock_guard lock(state->mutex);
        const std::uint32_t cell = StringCellAddress(registry, state->strings[name], value);
        call.Return(cell);
    });
    registry.Add("glGetStringi", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<const unsigned char* (*)(unsigned int, unsigned int)>("glGetStringi");
        if (function == nullptr) {
            call.Return(0);
            return;
        }
        const unsigned int name = call.Arg(0);
        const unsigned int index = call.Arg(1);
        std::string value;
        if (name == 0x1f03) {  // GL_EXTENSIONS
            // The enumerated list is the same filtered list the single-string
            // query answers with and that GL_NUM_EXTENSIONS counts. Handing the
            // guest the driver's own list would advertise entry points and
            // formats this container does not serve.
            const std::vector<std::string> advertised = AdvertisedExtensions();
            if (index >= advertised.size()) {
                call.Return(0);
                return;
            }
            value = advertised[index];
        } else {
            const unsigned char* text = function(name, index);
            if (text == nullptr) {
                call.Return(0);
                return;
            }
            value = reinterpret_cast<const char*>(text);
        }
        const unsigned long long key = (static_cast<unsigned long long>(name) << 32) | index;
        const std::lock_guard lock(state->mutex);
        const std::uint32_t cell =
            StringCellAddress(registry, state->indexed_strings[key], value);
        call.Return(cell);
    });
    registry.Add("glGetError", [state](HleCall& call) {
        static const auto function = Gl<unsigned int (*)(void)>("glGetError");
        if (function == nullptr) {
            call.Return(0u);
            return;
        }
        // The container's own probes take their errors aside instead of dropping
        // them, so the driver may hold nothing while the guest is still owed one.
        // GL keeps the first error, so the older of the two is the answer.
        const unsigned int fresh = function();
        if (fresh != 0) {
            PushGlError(state->pending_error, fresh);
        }
        call.Return(TakeGlError(state->pending_error));
    });
    registry.Add("glGetIntegerv", [state](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
        if (function == nullptr) {
            return;
        }
        const std::size_t length = ValueCountQuery(state->pending_error, call.Arg(0)) * sizeof(int);
        int* out = length != 0
                       ? reinterpret_cast<int*>(call.Mapped(call.Arg(1), length))
                       : nullptr;
        if (length != 0 && out == nullptr) {
            RejectBuffer("glGetIntegerv", call.Arg(1), length);
            return;
        }
        // These three answer for the surface the container serves, the way a
        // driver does, and not for the host context the driver happens to run.
        // They have to agree with GL_VERSION and GL_SHADING_LANGUAGE_VERSION
        // above: an engine reads all of them into the caps it validates itself
        // against, and a mismatch sends Unity 5.3 down a path its context does
        // not support (it printed "GPU not supported" and exited on the reverse
        // mismatch).
        const int context_version = CurrentContextVersion();
        switch (call.Arg(0)) {
            case 0x8ca6:  // GL_FRAMEBUFFER_BINDING
                // The container may serve the window from an offscreen frame.
                // The guest bound zero and has to keep hearing zero, or the
                // next engine that asks will treat the window as a foreign
                // target and stop drawing to it.
                function(call.Arg(0), out);
                if (image::IsInternalFramebuffer(static_cast<unsigned>(*out))) {
                    *out = 0;
                }
                return;
            case 0x0d33: {  // GL_MAX_TEXTURE_SIZE
                // The guest sizes its pages from this answer, and every ETC1 page
                // is decoded here on the CPU: a limit above the decoder's own
                // would let an engine pick a page that is then refused. Advertise
                // the one value both halves can honour.
                function(call.Arg(0), out);
                const int limit = Etc1MaxDimension();
                if (*out > limit) {
                    *out = limit;
                }
                return;
            }
            case 0x821b:  // GL_MAJOR_VERSION
                *out = context_version == 1 ? 1 : 3;
                return;
            case 0x821c:  // GL_MINOR_VERSION
                *out = 0;
                return;
            case 0x821d:  // GL_NUM_EXTENSIONS
                // The count has to match what glGetStringi enumerates and what
                // the single-string query returns, or an engine that probes the
                // enumerated path sees no extensions at all.
                *out = static_cast<int>(AdvertisedExtensions().size());
                return;
            case 0x86a2: {  // GL_NUM_COMPRESSED_TEXTURE_FORMATS
                // Same reason as the list below: the count has to include the
                // ETC1 entry this container adds when the driver omits it, and
                // it must be the same number the list can actually hold.
                *out = AdvertisedCompressedFormatCount(state->pending_error);
                return;
            }
            case 0x86a3: {  // GL_COMPRESSED_TEXTURE_FORMATS
                if (out == nullptr) {
                    return;
                }
                // The same vector the count above was derived from, so the guest
                // that sizes its buffer from the count always finds exactly that
                // many entries here, ETC1 included.
                const std::vector<int> formats = AdvertisedCompressedFormats(state->pending_error);
                for (std::size_t i = 0; i < formats.size(); ++i) {
                    out[i] = formats[i];
                }
                return;
            }
            default:
                function(call.Arg(0), out);
                return;
        }
    });
    registry.Add("glGetFloatv", [state](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, float*)>("glGetFloatv");
        if (function == nullptr) {
            return;
        }
        const std::size_t length = ValueCountQuery(state->pending_error, call.Arg(0)) * sizeof(float);
        float* out = length != 0
                         ? reinterpret_cast<float*>(call.Mapped(call.Arg(1), length))
                         : nullptr;
        if (length != 0 && out == nullptr) {
            RejectBuffer("glGetFloatv", call.Arg(1), length);
            return;
        }
        function(call.Arg(0), out);
    });
    registry.Add("glGetBooleanv", [state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned char*)>("glGetBooleanv");
        if (function == nullptr) {
            return;
        }
        const std::size_t length = ValueCountQuery(state->pending_error, call.Arg(0));
        unsigned char* out =
            length != 0
                ? reinterpret_cast<unsigned char*>(call.Mapped(call.Arg(1), length))
                : nullptr;
        if (length != 0 && out == nullptr) {
            RejectBuffer("glGetBooleanv", call.Arg(1), length);
            return;
        }
        function(call.Arg(0), out);
    });
    registry.Add("glGetShaderPrecisionFormat", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*, int*)>("glGetShaderPrecisionFormat");
        if (function == nullptr) {
            return;
        }
        int* range = call.Arg(2) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), 8)) : nullptr;
        int* precision =
            call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), 4)) : nullptr;
        if ((call.Arg(2) != 0 && range == nullptr) ||
            (call.Arg(3) != 0 && precision == nullptr)) {
            RejectBuffer("glGetShaderPrecisionFormat", call.Arg(2), 8);
            return;
        }
        function(call.Arg(0), call.Arg(1), range, precision);
    });

    // ---- state -------------------------------------------------------------

    registry.Add("glEnable", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glEnable");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDisable", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDisable");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glIsEnabled", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsEnabled");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glClear", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glClear");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glClearColor", [](HleCall& call) {
        static const auto function = Gl<void (*)(float, float, float, float)>("glClearColor");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3));
        }
    });
    // ES1 fixed-point twin of glClearColor. Untranslated it leaves the clear
    // colour at the context default, which is black.
    registry.Add("glClearColorx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int, int)>("glClearColorx");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glClearDepthf", [](HleCall& call) {
        static const auto function = Gl<void (*)(float)>("glClearDepthf");
        if (function != nullptr) function(FloatArg(call, 0));
    });
    registry.Add("glClearStencil", [](HleCall& call) {
        static const auto function = Gl<void (*)(int)>("glClearStencil");
        if (function != nullptr) function(static_cast<int>(call.Arg(0)));
    });
    registry.Add("glDepthFunc", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDepthFunc");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDepthMask", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned char)>("glDepthMask");
        if (function != nullptr) function(static_cast<unsigned char>(call.Arg(0)));
    });
    registry.Add("glDepthRangef", [](HleCall& call) {
        static const auto function = Gl<void (*)(float, float)>("glDepthRangef");
        if (function != nullptr) function(FloatArg(call, 0), FloatArg(call, 1));
    });
    registry.Add("glColorMask", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)>("glColorMask");
        if (function != nullptr) {
            function(static_cast<unsigned char>(call.Arg(0)),
                     static_cast<unsigned char>(call.Arg(1)),
                     static_cast<unsigned char>(call.Arg(2)),
                     static_cast<unsigned char>(call.Arg(3)));
        }
    });
    registry.Add("glViewport", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int, int, int)>("glViewport");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glScissor", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int, int, int)>("glScissor");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glBlendFunc", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, unsigned int)>("glBlendFunc");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glBlendFuncSeparate", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>(
                "glBlendFuncSeparate");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
        }
    });
    registry.Add("glBlendEquation", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glBlendEquation");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glBlendEquationSeparate", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBlendEquationSeparate");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glBlendColor", [](HleCall& call) {
        static const auto function = Gl<void (*)(float, float, float, float)>("glBlendColor");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3));
        }
    });
    registry.Add("glCullFace", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glCullFace");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glFrontFace", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glFrontFace");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glLogicOp", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glLogicOp");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glLineWidth", [](HleCall& call) {
        static const auto function = Gl<void (*)(float)>("glLineWidth");
        if (function != nullptr) function(FloatArg(call, 0));
    });
    registry.Add("glLineWidthx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int)>("glLineWidthx");
        if (function != nullptr) function(static_cast<int>(call.Arg(0)));
    });
    registry.Add("glPolygonOffset", [](HleCall& call) {
        static const auto function = Gl<void (*)(float, float)>("glPolygonOffset");
        if (function != nullptr) function(FloatArg(call, 0), FloatArg(call, 1));
    });
    registry.Add("glPolygonOffsetx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int)>("glPolygonOffsetx");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glHint", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, unsigned int)>("glHint");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glPixelStorei", [state](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, int)>("glPixelStorei");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)));
        }
        const int value = static_cast<int>(call.Arg(1));
        const std::lock_guard lock(state->mutex);
        switch (call.Arg(0)) {
            case 0x0cf5:  // GL_UNPACK_ALIGNMENT
                state->unpack_alignment = value;
                break;
            case 0x0cf2:  // GL_UNPACK_ROW_LENGTH
                state->unpack_row_length = value;
                break;
            case 0x0cf3:  // GL_UNPACK_SKIP_ROWS
                state->unpack_skip_rows = value;
                break;
            case 0x0cf4:  // GL_UNPACK_SKIP_PIXELS
                state->unpack_skip_pixels = value;
                break;
            case 0x806e:  // GL_UNPACK_IMAGE_HEIGHT
                state->unpack_image_height = value;
                break;
            case 0x806d:  // GL_UNPACK_SKIP_IMAGES
                state->unpack_skip_images = value;
                break;
            case 0x0d05:  // GL_PACK_ALIGNMENT
                state->pack_alignment = value;
                break;
            case 0x0d02:  // GL_PACK_ROW_LENGTH
                state->pack_row_length = value;
                break;
            case 0x0d03:  // GL_PACK_SKIP_ROWS
                state->pack_skip_rows = value;
                break;
            case 0x0d04:  // GL_PACK_SKIP_PIXELS
                state->pack_skip_pixels = value;
                break;
            default:
                break;
        }
    });
    // ES 2.0 has a single read buffer, so there is nothing to select there and
    // the call is a no-op. On an ES 3.0 context it is real state: it decides
    // which attachment glReadPixels and glBlitFramebuffer read from, and an
    // engine that selects GL_COLOR_ATTACHMENT0 for a readback gets the back
    // buffer instead when the selection is dropped.
    registry.Add("glReadBuffer", [](HleCall& call) {
        if (CurrentContextVersion() < 3) {
            return;
        }
        static const auto function = Gl<void (*)(unsigned int)>("glReadBuffer");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });

    registry.Add("glSampleCoverage", [](HleCall& call) {
        static const auto function = Gl<void (*)(float, unsigned char)>("glSampleCoverage");
        if (function != nullptr) {
            function(FloatArg(call, 0), static_cast<unsigned char>(call.Arg(1)));
        }
    });
    registry.Add("glSampleCoveragex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, unsigned char)>("glSampleCoveragex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<unsigned char>(call.Arg(1)));
        }
    });
    registry.Add("glStencilFunc", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int)>("glStencilFunc");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2));
        }
    });
    registry.Add("glStencilFuncSeparate", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, unsigned int)>("glStencilFuncSeparate");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)), call.Arg(3));
        }
    });
    registry.Add("glStencilMask", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glStencilMask");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glStencilMaskSeparate", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glStencilMaskSeparate");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glStencilOp", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int)>("glStencilOp");
        if (function != nullptr) function(call.Arg(0), call.Arg(1), call.Arg(2));
    });
    registry.Add("glStencilOpSeparate", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>(
                "glStencilOpSeparate");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
        }
    });

    registry.Add("glGenBuffers", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, unsigned int*)>("glGenBuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenBuffers", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteBuffers", [&registry, state](HleCall& call) {
        static const auto function = Gl<void (*)(int, const unsigned int*)>("glDeleteBuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteBuffers", call.Arg(1), names, length, count)) {
            return;
        }
        std::vector<std::uint32_t> released;
        if (names.bytes != nullptr) {
            // A range still mapped from a deleted buffer has nowhere to go, and a
            // buffer that reuses the name would inherit it and the index bounds.
            const auto* values = reinterpret_cast<const unsigned int*>(names.bytes);
            const std::lock_guard lock(state->mutex);
            const std::uint32_t group = ShareGroup(*state);
            for (int i = 0; i < count; ++i) {
                if (values[i] == 0) {
                    continue;  // the driver ignores it, and it is what unbound means
                }
                const std::uint64_t name = BufferKey(group, values[i]);
                if (const auto found = state->mappings.find(name); found != state->mappings.end()) {
                    released.push_back(found->second.cell);
                    state->mappings.erase(found);
                }
                state->index_max.erase(name);
                state->element_data.erase(name);
            }
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
        for (const std::uint32_t cell : released) {
            if (cell != 0) {
                registry.ReleaseData(cell);
            }
        }
    });
    registry.Add("glBindBuffer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1));
        }
    });
    // The offset and size are GLintptr and GLsizeiptr: 32-bit and signed on the
    // guest, widened with their sign so the driver checks exactly what was passed.
    // No guest memory is involved.
    registry.Add("glBindBufferRange", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, std::intptr_t, std::ptrdiff_t)>(
                "glBindBufferRange");
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0), call.Arg(1), call.Arg(2), static_cast<std::int32_t>(call.Arg(3)),
                 static_cast<std::int32_t>(call.Arg(4)));
    });
    registry.Add("glBufferData", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, std::ptrdiff_t, const void*, unsigned int)>("glBufferData");
        if (function == nullptr) {
            return;
        }
        const std::ptrdiff_t size = static_cast<std::int32_t>(call.Arg(1));
        if (size < 0) {
            return;
        }
        // `data` is a pointer to the new contents (or null), never an offset.
        // Null is a legal size-only allocation and must stay null instead of
        // being turned into a zero-filled staging block.
        void* data = nullptr;
        if (call.Arg(2) != 0) {
            StagedRead staged(registry, call, call.Arg(2), static_cast<std::size_t>(size));
            if (!staged.ok()) {
                RejectBuffer("glBufferData", call.Arg(2), static_cast<std::size_t>(size));
                return;
            }
            data = staged.bytes();
            function(call.Arg(0), size, data, call.Arg(3));
            UpdateIndexMax(state, call.Arg(0), static_cast<std::size_t>(size), true,
                           static_cast<const std::byte*>(data));
            UpdateElementData(state, call.Arg(0), 0, static_cast<std::size_t>(size), true,
                              static_cast<const std::byte*>(data));
            return;
        }
        function(call.Arg(0), size, nullptr, call.Arg(3));
        UpdateIndexMax(state, call.Arg(0), static_cast<std::size_t>(size), true, nullptr);
        UpdateElementData(state, call.Arg(0), 0, static_cast<std::size_t>(size), true, nullptr);
    });
    registry.Add("glBufferSubData", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, std::ptrdiff_t, std::ptrdiff_t, const void*)>(
                "glBufferSubData");
        if (function == nullptr) {
            return;
        }
        const std::ptrdiff_t offset = static_cast<std::int32_t>(call.Arg(1));
        const std::ptrdiff_t size = static_cast<std::int32_t>(call.Arg(2));
        if (offset < 0 || size < 0) {
            return;
        }
        StagedRead staged(registry, call, call.Arg(3), static_cast<std::size_t>(size));
        if (!staged.ok()) {
            RejectBuffer("glBufferSubData", call.Arg(3), static_cast<std::size_t>(size));
            return;
        }
        function(call.Arg(0), offset, size, staged.bytes());
        UpdateIndexMax(state, call.Arg(0), static_cast<std::size_t>(size), false,
                       static_cast<const std::byte*>(staged.bytes()));
        UpdateElementData(state, call.Arg(0), static_cast<std::size_t>(offset),
                          static_cast<std::size_t>(size), false,
                          static_cast<const std::byte*>(staged.bytes()));
    });
    registry.Add("glGetBufferParameteriv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetBufferParameteriv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetBufferParameteriv", call.Arg(2), sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });
    const auto map_buffer = [&registry, state](unsigned int target, std::intptr_t offset,
                                               std::intptr_t length, bool read, bool writable) {
        if (offset < 0 || length <= 0 ||
            static_cast<std::uint64_t>(offset) + static_cast<std::uint64_t>(length) >
                0x7fffffffull ||
            length > static_cast<std::int64_t>(kMaxStagedBytes)) {
            return 0u;
        }
        const std::uint32_t cell = registry.AllocateData(static_cast<std::uint32_t>(length));
        if (cell == 0) {
            return 0u;
        }
        auto* staging = static_cast<std::byte*>(registry.Arena().Ptr(cell));
        if (staging == nullptr) {
            registry.ReleaseData(cell);
            return 0u;
        }
        std::memset(staging, 0, static_cast<std::size_t>(length));
        if (read) {
            ReadBackRange(target, offset, length, staging);
        }
        std::uint32_t replaced = 0;
        {
            const std::lock_guard lock(state->mutex);
            const std::uint32_t owner = BoundBuffer(target);
            GlesState::Mapping& mapping =
                state->mappings[BufferKey(ShareGroup(*state), owner)];
            replaced = mapping.cell;
            mapping.cell = cell;
            mapping.offset = offset;
            mapping.length = length;
            mapping.buffer = owner;
            mapping.target = target;
            mapping.writable = writable;
        }
        if (replaced != 0) {
            registry.ReleaseData(replaced);
        }
        return cell;
    };
    const auto unmap_buffer = [&registry, state](unsigned int target) {
        GlesState::Mapping mapping;
        std::uint64_t owner = 0;
        bool mapped = false;
        {
            const std::lock_guard lock(state->mutex);
            if (FindMapping(*state, target, &mapping, &owner)) {
                state->mappings.erase(owner);
                mapped = true;
            }
        }
        if (!mapped || mapping.cell == 0) {
            return 0;  // the driver answers GL_FALSE for an unmapped target
        }
        if (mapping.writable) {
            UploadMappedRange(registry, state, target, mapping, 0, mapping.length);
        }
        registry.ReleaseData(mapping.cell);
        return 1;  // GL_TRUE
    };
    // glMapBufferRange and glMapBufferOES hand the guest a pointer into the
    // driver's buffer. That memory is host memory the guest cannot address, so
    // the range is mapped through a staging cell instead: filled from the driver
    // when the guest asked for the old contents, uploaded back on unmap.
    // Answering null here lost everything an engine wrote through the pointer --
    // dynamic geometry never reached the GPU while every call counter looked
    // healthy.
    registry.Add("glMapBufferRange", [map_buffer](HleCall& call) {
        const unsigned int target = call.Arg(0);
        const std::intptr_t offset = static_cast<std::int32_t>(call.Arg(1));
        const std::intptr_t length = static_cast<std::int32_t>(call.Arg(2));
        const unsigned int access = call.Arg(3);
        const bool read = (access & 0x0001u) != 0;       // GL_MAP_READ_BIT
        const bool writable = (access & 0x0002u) != 0;   // GL_MAP_WRITE_BIT
        call.Return(map_buffer(target, offset, length, read, writable));
    });
    registry.Add("glUnmapBuffer", [unmap_buffer](HleCall& call) {
        call.Return(unmap_buffer(call.Arg(0)));
    });
    // GL_OES_mapbuffer is the ES 2.0 spelling Unity uses whenever the driver
    // advertises it. The generated entry point skipped the pointer return and
    // answered zero, so every mapped geometry or texture update silently became
    // a no-op: characters stayed in bind pose and textures never changed.
    registry.Add("glMapBufferOES", [state, map_buffer](HleCall& call) {
        const unsigned int target = call.Arg(0);
        const unsigned int access = call.Arg(1);
        constexpr unsigned int kReadOnlyOes = 0x88b8;   // GL_READ_ONLY_OES
        constexpr unsigned int kWriteOnlyOes = 0x88b9;  // GL_WRITE_ONLY_OES
        constexpr unsigned int kReadWriteOes = 0x88ba;  // GL_READ_WRITE_OES
        if (access != kReadOnlyOes && access != kWriteOnlyOes && access != kReadWriteOes) {
            call.Return(0);
            return;
        }
        static const auto get_buffer_parameter =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetBufferParameteriv");
        if (get_buffer_parameter == nullptr) {
            call.Return(0);
            return;
        }
        int size = 0;
        get_buffer_parameter(target, 0x8764 /* GL_BUFFER_SIZE */, &size);
        StashHostError(state->pending_error);
        if (size <= 0) {
            call.Return(0);
            return;
        }
        call.Return(map_buffer(target, 0, size, access != kWriteOnlyOes, access != kReadOnlyOes));
    });
    registry.Add("glUnmapBufferOES", [unmap_buffer](HleCall& call) {
        call.Return(unmap_buffer(call.Arg(0)));
    });
    registry.Add("glFlushMappedBufferRange", [&registry, state](HleCall& call) {
        const unsigned int target = call.Arg(0);
        const std::intptr_t offset = static_cast<std::int32_t>(call.Arg(1));
        const std::intptr_t length = static_cast<std::int32_t>(call.Arg(2));
        if (offset < 0 || length <= 0) {
            return;
        }
        GlesState::Mapping mapping;
        std::uint64_t owner = 0;
        bool mapped = false;
        {
            const std::lock_guard lock(state->mutex);
            mapped = FindMapping(*state, target, &mapping, &owner);
        }
        if (!mapped) {
            return;
        }
        // A flushed range has to reach the driver now: an engine that streams
        // geometry maps once, writes, flushes and draws every frame, and only
        // unmaps when the buffer is recycled. Waiting for the unmap left the
        // driver reading the buffer's previous contents, so every dynamic draw
        // came out of zeroed vertices with nothing in the log to show it.
        UploadMappedRange(registry, state, target, mapping, offset, length);
    });

    // ---- GL_OES_framebuffer_object (GLES 1.x extension) -------------------
    // These names must go through libGLESv1_CM.so: the guest can be running an
    // ES 1.x context, where the OES extension is the API and the GLES 2.0 core
    // entry points are not a valid substitute. Keep the same guest-buffer
    // checks as the core handlers above before passing pointers to the driver.
    registry.Add("glGenFramebuffersOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int*)>("glGenFramebuffersOES");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenFramebuffersOES", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteFramebuffersOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, const unsigned int*)>("glDeleteFramebuffersOES");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteFramebuffersOES", call.Arg(1), names, length, count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    registry.Add("glBindFramebufferOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int)>("glBindFramebufferOES");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
	});
    registry.Add("glIsFramebufferOES", [](HleCall& call) {
        static const auto function = Gl1<unsigned char (*)(unsigned int)>("glIsFramebufferOES");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glCheckFramebufferStatusOES", [](HleCall& call) {
        static const auto function =
            Gl1<unsigned int (*)(unsigned int)>("glCheckFramebufferStatusOES");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glFramebufferTexture2DOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, unsigned int, unsigned int, int)>(
                "glFramebufferTexture2DOES");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3),
                     static_cast<int>(call.Arg(4)));
        }
    });
    registry.Add("glFramebufferRenderbufferOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>(
                "glFramebufferRenderbufferOES");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
        }
    });
    registry.Add("glGenRenderbuffersOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int*)>("glGenRenderbuffersOES");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenRenderbuffersOES", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteRenderbuffersOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, const unsigned int*)>("glDeleteRenderbuffersOES");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteRenderbuffersOES", call.Arg(1), names, length, count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    registry.Add("glBindRenderbufferOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int)>("glBindRenderbufferOES");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glIsRenderbufferOES", [](HleCall& call) {
        static const auto function =
            Gl1<unsigned char (*)(unsigned int)>("glIsRenderbufferOES");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glRenderbufferStorageOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int, int)>("glRenderbufferStorageOES");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glGetFramebufferAttachmentParameterivOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, unsigned int, int*)>(
                "glGetFramebufferAttachmentParameterivOES");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetFramebufferAttachmentParameterivOES", call.Arg(3), sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), call.Arg(2), out);
    });
    registry.Add("glGetRenderbufferParameterivOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetRenderbufferParameterivOES");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetRenderbufferParameterivOES", call.Arg(2), sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });
    registry.Add("glGenerateMipmapOES", [state](HleCall& call) {
        static const HostExtension<void (*)(unsigned int)> function(kGenerateMipmap);
        function(state->pending_error, call.Arg(0));
    });

    // Blend state beyond glBlendFunc is an extension on GLES 1.x, so its names
    // differ from the ES 2 ones.
    registry.Add("glBlendFuncSeparateOES", [state](HleCall& call) {
        static const HostExtension<void (*)(unsigned int, unsigned int, unsigned int,
                                            unsigned int)>
            function(kBlendFuncSeparate);
        function(state->pending_error, call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
    });
    registry.Add("glBlendEquationOES", [state](HleCall& call) {
        static const HostExtension<void (*)(unsigned int)> function(kBlendEquation);
        function(state->pending_error, call.Arg(0));
    });
    registry.Add("glBlendEquationSeparateOES", [state](HleCall& call) {
        static const HostExtension<void (*)(unsigned int, unsigned int)> function(
            kBlendEquationSeparate);
        function(state->pending_error, call.Arg(0), call.Arg(1));
    });

    registry.Add("glIsBuffer", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsBuffer");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });

    // ---- shaders and programs ---------------------------------------------

    registry.Add("glCreateShader", [](HleCall& call) {
        static const auto function = Gl<unsigned int (*)(unsigned int)>("glCreateShader");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glCreateProgram", [](HleCall& call) {
        static const auto function = Gl<unsigned int (*)(void)>("glCreateProgram");
        const unsigned int program = function != nullptr ? function() : 0;
        static std::atomic<unsigned> seen{0};
        if (seen.fetch_add(1, std::memory_order_relaxed) < 8) {
            ARMBAT_LOG_DEBUG("Armbat", "gles: createProgram -> %u", program);
        }
        if (program == 0) {
            static const auto get_error = Gl<unsigned int (*)(void)>("glGetError");
            ARMBAT_LOG_WARN("Armbat", "gles: createProgram failed, error=0x%x",
                                get_error != nullptr ? get_error() : 0);
        }
        call.Return(program);
    });
    // The driver is handed one contiguous copy of the source. A guest may split
    // its shader into any number of strings, and a call dropped on an arbitrary
    // count limit leaves the driver with no text at all: the compile then fails
    // with an empty info log and a zero source length, which reads like a driver
    // verdict instead of a call that never reached it.
    registry.Add("glShaderSource", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const char* const*, const int*)>("glShaderSource");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(1));
        if (count <= 0 || count > 4096) {
            static std::atomic<unsigned> dropped{0};
            if (dropped.fetch_add(1, std::memory_order_relaxed) < 8) {
                ARMBAT_LOG_WARN("Armbat",
                                    "gles: glShaderSource shader=%u dropped, count=%d",
                                    call.Arg(0), count);
            }
            return;
        }
        std::vector<std::uint32_t> pointers(static_cast<std::size_t>(count), 0);
        const std::size_t pointer_bytes = pointers.size() * sizeof(std::uint32_t);
        if (!call.CopyIn(call.Arg(2), pointers.data(), pointer_bytes)) {
            RejectBuffer("glShaderSource", call.Arg(2), pointer_bytes);
            return;
        }
        std::vector<int> lengths(static_cast<std::size_t>(count), -1);
        if (call.Arg(3) != 0 &&
            !call.CopyIn(call.Arg(3), lengths.data(), lengths.size() * sizeof(int))) {
            RejectBuffer("glShaderSource", call.Arg(3), lengths.size() * sizeof(int));
            return;
        }
        // The sources are copied so the driver never scans guest memory looking
        // for a terminator it was not promised.
        std::string source;
        for (int i = 0; i < count; ++i) {
            const std::uint32_t pointer = pointers[static_cast<std::size_t>(i)];
            if (pointer == 0) {
                continue;
            }
            if (lengths[static_cast<std::size_t>(i)] < 0) {
                std::string text;
                if (!call.ReadCString(pointer, text, 1u << 20)) {
                    RejectBuffer("glShaderSource", pointer, 1);
                    return;
                }
                source += text;
            } else {
                const std::size_t length =
                    static_cast<std::size_t>(lengths[static_cast<std::size_t>(i)]);
                const std::byte* text = call.Mapped(pointer, length);
                if (text == nullptr) {
                    RejectBuffer("glShaderSource", pointer, length);
                    return;
                }
                source.append(reinterpret_cast<const char*>(text), length);
            }
        }
        static std::atomic<unsigned> traced{0};
        if (source.empty() && traced.fetch_add(1, std::memory_order_relaxed) < 8) {
            ARMBAT_LOG_WARN("Armbat",
                                "gles: glShaderSource shader=%u got an empty source, count=%d",
                                call.Arg(0), count);
        }
        const char* text = source.c_str();
        function(call.Arg(0), 1, &text, nullptr);
    });
    registry.Add("glCompileShader", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glCompileShader");
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0));
        // The verdict is taken here, not when the engine asks: a failed shader
        // is often deleted before its status is queried, and then the only
        // trace left is a subsystem that silently turns itself off.
        static const auto get_shaderiv =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetShaderiv");
        if (get_shaderiv == nullptr) {
            return;
        }
        int status = 1;
        get_shaderiv(call.Arg(0), 0x8b81 /* GL_COMPILE_STATUS */, &status);
        if (status != 0) {
            return;
        }
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 8) {
            return;
        }
        int type = 0;
        get_shaderiv(call.Arg(0), 0x8b4f /* GL_SHADER_TYPE */, &type);
        char text[1024] = {};
        int written = 0;
        static const auto info_log =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderInfoLog");
        if (info_log != nullptr) {
            info_log(call.Arg(0), static_cast<int>(sizeof(text)), &written, text);
        }
        ARMBAT_LOG_WARN("Armbat", "gles: compile failed shader=%u type=0x%x: %s", call.Arg(0), type,
                        text);
    });
    // ---- debug annotations -------------------------------------------------
    // GL_EXT_debug_label, GL_EXT_debug_marker and GL_KHR_debug carry nothing
    // but names and markers for an external debugger. The container has none,
    // so every entry point in the family answers and returns. They must answer
    // though: the extension string forwarded from the driver names the family,
    // an engine resolves the whole group while starting up and keeps the
    // pointers, and the ones it calls are not null-checked -- a null here is a
    // branch to address zero the moment a title labels its first texture.
    // Only the spellings the NDK's GLES headers do not declare are named here.
    // tools/gen_gles.py can emit nothing else, and an engine that resolves
    // ARB_debug_output, AMD_debug_output or GREMEDY_string_marker asks for these
    // next to the KHR ones. EXT_debug_label, EXT_debug_marker, KHR_debug and the
    // ES 3.2 core names come from the generated half, which reads the headers.
    for (const char* name : {"glDebugMessageControlARB",  "glDebugMessageInsertARB",
                             "glDebugMessageCallbackARB", "glGetDebugMessageLogARB",
                             "glDebugMessageEnableAMD",   "glDebugMessageInsertAMD",
                             "glDebugMessageCallbackAMD", "glGetDebugMessageLogAMD",
                             "glStringMarkerGREMEDY"}) {
        // A message log answers zero records; everything else is void.
        registry.Add(name, [](HleCall& call) { call.Return(0); });
    }
    registry.Add("glReleaseShaderCompiler", [](HleCall&) {
        static const auto function = Gl<void (*)(void)>("glReleaseShaderCompiler");
        if (function != nullptr) function();
    });
    registry.Add("glShaderBinary", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, const unsigned int*, unsigned int, const void*, int)>("glShaderBinary");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        const int binary_length = static_cast<int>(call.Arg(4));
        if (count < 0 || count > 4096 || binary_length < 0) {
            return;
        }
        const std::size_t names_length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), names_length);
        const Buffer binary =
            GuestBuffer(call, call.Arg(3), static_cast<std::size_t>(binary_length));
        if (!RequireArray("glShaderBinary", call.Arg(1), names, names_length, count) ||
            !CheckBuffer("glShaderBinary", call.Arg(3), binary,
                         static_cast<std::size_t>(binary_length))) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes), call.Arg(2), binary.bytes,
                 binary_length);
    });
    // The program-binary pair is driver work, not a stub. An engine caches the
    // linked program and reads GL_LINK_STATUS right after loading it, so a
    // handler that silently returns nothing is indistinguishable from a
    // shader that failed to compile. The host driver validates the blob the
    // same way the device does and reports a rejected one through glGetError.
    registry.Add("glProgramBinary", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, const void*, int)>("glProgramBinary");
        if (function == nullptr) {
            return;
        }
        const int length = static_cast<int>(call.Arg(3));
        if (length < 0) {
            return;
        }
        const Buffer binary = GuestBuffer(call, call.Arg(2), static_cast<std::size_t>(length));
        if (!CheckBuffer("glProgramBinary", call.Arg(2), binary,
                         static_cast<std::size_t>(length)) ||
            (length > 0 && binary.bytes == nullptr)) {
            return;
        }
        function(call.Arg(0), call.Arg(1), binary.bytes, length);
    });
    registry.Add("glGetProgramBinary", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, int, int*, unsigned int*, void*)>(
            "glGetProgramBinary");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(1));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(2) != 0
                          ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                          : nullptr;
        unsigned int* format =
            call.Arg(3) != 0
                ? reinterpret_cast<unsigned int*>(call.Mapped(call.Arg(3), sizeof(unsigned int)))
                : nullptr;
        const Buffer binary = GuestBuffer(call, call.Arg(4), static_cast<std::size_t>(size));
        if (call.Arg(3) == 0 || format == nullptr ||
            (call.Arg(2) != 0 && length == nullptr) ||
            !CheckBuffer("glGetProgramBinary", call.Arg(4), binary,
                         static_cast<std::size_t>(size)) ||
            (size > 0 && binary.bytes == nullptr)) {
            return;
        }
        function(call.Arg(0), size, length, format, binary.bytes);
    });
    // GLES2 engines store and reload programs through the OES aliases; leaving
    // them as zero-return stubs makes every cached program read as a link failure.
    registry.Add("glProgramBinaryOES", [](HleCall& call) {
        const auto function =
            GlProgramBinaryEntry<void (*)(unsigned int, unsigned int, const void*, int)>(
                "glProgramBinaryOES", "glProgramBinary");
        if (function == nullptr) {
            return;
        }
        const int length = static_cast<int>(call.Arg(3));
        if (length < 0) {
            return;
        }
        const Buffer binary = GuestBuffer(call, call.Arg(2), static_cast<std::size_t>(length));
        if (!CheckBuffer("glProgramBinaryOES", call.Arg(2), binary,
                         static_cast<std::size_t>(length)) ||
            (length > 0 && binary.bytes == nullptr)) {
            return;
        }
        function(call.Arg(0), call.Arg(1), binary.bytes, length);
    });
    registry.Add("glGetProgramBinaryOES", [](HleCall& call) {
        const auto function =
            GlProgramBinaryEntry<void (*)(unsigned int, int, int*, unsigned int*, void*)>(
                "glGetProgramBinaryOES", "glGetProgramBinary");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(1));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(2) != 0
                          ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                          : nullptr;
        unsigned int* format =
            call.Arg(3) != 0
                ? reinterpret_cast<unsigned int*>(call.Mapped(call.Arg(3), sizeof(unsigned int)))
                : nullptr;
        const Buffer binary = GuestBuffer(call, call.Arg(4), static_cast<std::size_t>(size));
        if (call.Arg(3) == 0 || format == nullptr ||
            (call.Arg(2) != 0 && length == nullptr) ||
            !CheckBuffer("glGetProgramBinaryOES", call.Arg(4), binary,
                         static_cast<std::size_t>(size)) ||
            (size > 0 && binary.bytes == nullptr)) {
            return;
        }
        function(call.Arg(0), size, length, format, binary.bytes);
    });
    registry.Add("glAttachShader", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glAttachShader");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glDetachShader", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glDetachShader");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glLinkProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glLinkProgram");
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0));
        MatchUniformPrecision(call.Arg(0), function);
    });
    registry.Add("glValidateProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glValidateProgram");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glUseProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glUseProgram");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDeleteShader", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDeleteShader");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDeleteProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDeleteProgram");
        if (function != nullptr) function(call.Arg(0));
    });
    // A shader that fails to compile or link is deleted and the engine silently
    // drops the feature, so the reason has to be read out of the driver while
    // the object still exists.
    registry.Add("glGetShaderiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetShaderiv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetShaderiv", call.Arg(2), sizeof(int));
            return;
        }
        const unsigned int shader = call.Arg(0);
        const unsigned int name = call.Arg(1);
        if (MissingObject(call, shader, "glGetShaderiv")) {
            *out = 0;
            return;
        }
        function(shader, name, out);
        if (name != 0x8b81 /* GL_COMPILE_STATUS */ || *out != 0) {
            return;
        }
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 8) {
            return;
        }
        char log[1024] = {};
        int written = 0;
        static const auto info_log =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderInfoLog");
        if (info_log != nullptr) {
            info_log(shader, static_cast<int>(sizeof(log)), &written, log);
        }
        ARMBAT_LOG_WARN("Armbat", "gles: shader %u failed: %s", shader, log);
        int length = 0;
        function(shader, 0x8b84 /* GL_INFO_LOG_LENGTH */, &length);
        int source_length = 0;
        function(shader, 0x8b88 /* GL_SHADER_SOURCE_LENGTH */, &source_length);
        if (source_length > 0 && source_length < (1 << 20)) {
            std::string source(static_cast<std::size_t>(source_length), '\0');
            int copied = 0;
            static const auto get_source =
                Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderSource");
            if (get_source != nullptr) {
                get_source(shader, source_length, &copied, source.data());
            }
            ARMBAT_LOG_WARN("Armbat",
                                "gles: shader %u source is %d chars, %s", shader, copied,
                                source.find("#include") == std::string::npos
                                    ? "no include directive reached the driver"
                                    : "include directives were not inlined");
            std::size_t start = 0;
            unsigned line_number = 1;
            while (start < source.size() && line_number <= 400) {
                std::size_t end = source.find('\n', start);
                if (end == std::string::npos) {
                    end = source.size();
                }
                const std::string line = source.substr(start, end - start);
                if (!line.empty()) {
                    ARMBAT_LOG_WARN("Armbat", "gles: %3u | %s",
                                        line_number, line.c_str());
                }
                start = end + 1;
                ++line_number;
            }
        }
    });
    registry.Add("glGetProgramiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetProgramiv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetProgramiv", call.Arg(2), sizeof(int));
            return;
        }
        const unsigned int program = call.Arg(0);
        const unsigned int name = call.Arg(1);
        if (MissingObject(call, program, "glGetProgramiv")) {
            *out = 0;
            return;
        }
        function(program, name, out);
        if (name == 0x8b86 /* GL_ACTIVE_UNIFORMS */ || name == 0x8b89 /* GL_ACTIVE_ATTRIBUTES */
            || program == 0) {
            static std::atomic<unsigned> counted{0};
            if (counted.fetch_add(1, std::memory_order_relaxed) < 24) {
                ARMBAT_LOG_DEBUG("Armbat",
                                    "gles: programiv program=%u name=0x%x -> %d", program, name, *out);
            }
        }
        if (name != 0x8b82 /* GL_LINK_STATUS */ || *out != 0) {
            return;
        }
        static std::atomic<unsigned> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 8) {
            return;
        }
        char log[1024] = {};
        int written = 0;
        static const auto info_log =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetProgramInfoLog");
        if (info_log != nullptr) {
            info_log(program, static_cast<int>(sizeof(log)), &written, log);
        }
        ARMBAT_LOG_WARN("Armbat", "gles: program %u failed: %s caller=%s", program, log,
                        armbat::DescribeGuestAddress(call.Machine().Reg(14)).c_str());
        unsigned int shaders[8] = {};
        int attached = 0;
        static const auto get_attached =
            Gl<void (*)(unsigned int, int, int*, unsigned int*)>("glGetAttachedShaders");
        if (get_attached != nullptr) {
            get_attached(program, 8, &attached, shaders);
        }
        static const auto shader_info =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderInfoLog");
        for (int i = 0; i < attached && i < 8; ++i) {
            char text[1024] = {};
            int size = 0;
            if (shader_info != nullptr) {
                shader_info(shaders[i], static_cast<int>(sizeof(text)), &size, text);
            }
            ARMBAT_LOG_WARN("Armbat", "gles: program %u shader %u: %s",
                                program, shaders[i], text);
        }
    });
    registry.Add("glGetShaderInfoLog", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderInfoLog");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(1));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(2) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                                       : nullptr;
        const Buffer log = GuestBuffer(call, call.Arg(3), static_cast<std::size_t>(size));
        if ((call.Arg(2) != 0 && length == nullptr) ||
            !CheckBuffer("glGetShaderInfoLog", call.Arg(3), log, static_cast<std::size_t>(size))) {
            return;
        }
        function(call.Arg(0), size, length, static_cast<char*>(log.bytes));
    });
    registry.Add("glGetProgramInfoLog", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetProgramInfoLog");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(1));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(2) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                                       : nullptr;
        const Buffer log = GuestBuffer(call, call.Arg(3), static_cast<std::size_t>(size));
        if ((call.Arg(2) != 0 && length == nullptr) ||
            !CheckBuffer("glGetProgramInfoLog", call.Arg(3), log, static_cast<std::size_t>(size))) {
            return;
        }
        function(call.Arg(0), size, length, static_cast<char*>(log.bytes));
    });
    registry.Add("glGetShaderSource", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int*, char*)>("glGetShaderSource");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(1));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(2) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                                       : nullptr;
        const Buffer source = GuestBuffer(call, call.Arg(3), static_cast<std::size_t>(size));
        if ((call.Arg(2) != 0 && length == nullptr) ||
            !CheckBuffer("glGetShaderSource", call.Arg(3), source, static_cast<std::size_t>(size))) {
            return;
        }
        function(call.Arg(0), size, length, static_cast<char*>(source.bytes));
    });
    registry.Add("glGetAttachedShaders", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int*, unsigned int*)>("glGetAttachedShaders");
        if (function == nullptr) {
            return;
        }
        const int max_count = static_cast<int>(call.Arg(1));
        if (max_count < 0 || max_count > 65536) {
            return;
        }
        int* count = call.Arg(2) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)))
                                      : nullptr;
        const std::size_t length =
            static_cast<std::size_t>(max_count) * sizeof(unsigned int);
        const Buffer shaders = GuestBuffer(call, call.Arg(3), length);
        if ((call.Arg(2) != 0 && count == nullptr) ||
            !RequireArray("glGetAttachedShaders", call.Arg(3), shaders, length, max_count)) {
            return;
        }
        function(call.Arg(0), max_count, count,
                 static_cast<unsigned int*>(shaders.bytes));
    });
    registry.Add("glGetAttribLocation", [](HleCall& call) {
        static const auto function =
            Gl<int (*)(unsigned int, const char*)>("glGetAttribLocation");
        if (function == nullptr) {
            call.Return(0xffffffffu);
            return;
        }
        std::string name;
        if (!call.ReadCString(call.Arg(1), name, 1024)) {
            call.Return(0xffffffffu);
            return;
        }
        call.Return(static_cast<std::uint32_t>(function(call.Arg(0), name.c_str())));
    });
    // GLES 3.0 uniform block reflection. Engines size per-block buffers from
    // these answers (Unity 5.x does for every ES3 program it loads). Program
    // validation, errors and out-parameter semantics are left to the driver;
    // only the guest ranges it will touch are checked here.
    registry.Add("glGetUniformBlockIndex", [](HleCall& call) {
        static const auto function =
            Gl<unsigned int (*)(unsigned int, const char*)>("glGetUniformBlockIndex");
        std::string name;
        if (function == nullptr || !call.ReadCString(call.Arg(1), name, 1024)) {
            call.Return(0xffffffffu);  // GL_INVALID_INDEX
            return;
        }
        call.Return(function(call.Arg(0), name.c_str()));
    });
    registry.Add("glGetActiveUniformBlockiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, int*)>("glGetActiveUniformBlockiv");
        const unsigned int program = call.Arg(0);
        const unsigned int index = call.Arg(1);
        const unsigned int pname = call.Arg(2);
        // GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES writes one entry per active
        // uniform of the block; every other name writes a single value. The
        // count has no fixed GL limit: the guest range check below bounds it
        // by what is actually mapped.
        std::size_t count = 1;
        if (pname == 0x8a43 && function != nullptr) {
            int active = 0;
            function(program, index, 0x8a42 /* GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS */, &active);
            if (active < 0) return;
            count = active > 0 ? static_cast<std::size_t>(active) : 1;
        }
        const std::size_t bytes = count * sizeof(int);
        const Buffer params = GuestBuffer(call, call.Arg(3), bytes);
        if (params.bytes == nullptr) {
            RejectBuffer("glGetActiveUniformBlockiv", call.Arg(3), bytes);
            return;
        }
        if (function == nullptr) {
            return;
        }
        function(program, index, pname, static_cast<int*>(params.bytes));
    });
    registry.Add("glGetActiveUniformBlockName", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, int*, char*)>("glGetActiveUniformBlockName");
        const int size = static_cast<int>(call.Arg(2));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)))
                                       : nullptr;
        const Buffer name = GuestBuffer(call, call.Arg(4), static_cast<std::size_t>(size));
        if ((call.Arg(3) != 0 && length == nullptr) ||
            !CheckBuffer("glGetActiveUniformBlockName", call.Arg(4), name, static_cast<std::size_t>(size))) {
            return;
        }
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0), call.Arg(1), size, length, static_cast<char*>(name.bytes));
    });
    registry.Add("glGetActiveUniformsiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const unsigned int*, unsigned int, int*)>("glGetActiveUniformsiv");
        const int count = static_cast<int>(call.Arg(1));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t bytes = static_cast<std::size_t>(count) * sizeof(int);
        const Buffer indices = GuestBuffer(call, call.Arg(2), bytes);
        const Buffer params = GuestBuffer(call, call.Arg(4), bytes);
        if (!CheckBuffer("glGetActiveUniformsiv", call.Arg(2), indices, bytes) ||
            !CheckBuffer("glGetActiveUniformsiv", call.Arg(4), params, bytes)) {
            return;
        }
        if (function == nullptr || (count > 0 && (indices.bytes == nullptr || params.bytes == nullptr))) {
            return;
        }
        function(call.Arg(0), count, static_cast<const unsigned int*>(indices.bytes), call.Arg(3),
                 static_cast<int*>(params.bytes));
    });
    registry.Add("glGetUniformLocation", [](HleCall& call) {
        static const auto function =
            Gl<int (*)(unsigned int, const char*)>("glGetUniformLocation");
        if (function == nullptr) {
            call.Return(0xffffffffu);
            return;
        }
        std::string name;
        if (!call.ReadCString(call.Arg(1), name, 1024)) {
            call.Return(0xffffffffu);
            return;
        }
        if (MissingObject(call, call.Arg(0), "glGetUniformLocation")) {
            call.Return(0xffffffffu);
            return;
        }
        call.Return(static_cast<std::uint32_t>(function(call.Arg(0), name.c_str())));
    });
    registry.Add("glBindAttribLocation", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, const char*)>("glBindAttribLocation");
        if (function == nullptr) {
            return;
        }
        std::string name;
        if (!call.ReadCString(call.Arg(2), name, 1024)) {
            return;
        }
        function(call.Arg(0), call.Arg(1), name.c_str());
    });
    registry.Add("glGetActiveAttrib", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, int*, int*, unsigned int*, char*)>(
                "glGetActiveAttrib");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(2));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)))
                                       : nullptr;
        int* components =
            call.Arg(4) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(4), sizeof(int))) : nullptr;
        unsigned int* type =
            call.Arg(5) != 0
                ? reinterpret_cast<unsigned int*>(call.Mapped(call.Arg(5), sizeof(unsigned int)))
                : nullptr;
        const Buffer name = GuestBuffer(call, call.Arg(6), static_cast<std::size_t>(size));
        if ((call.Arg(3) != 0 && length == nullptr) ||
            (call.Arg(4) != 0 && components == nullptr) ||
            (call.Arg(5) != 0 && type == nullptr) ||
            !CheckBuffer("glGetActiveAttrib", call.Arg(6), name, static_cast<std::size_t>(size))) {
            return;
        }
        if (MissingObject(call, call.Arg(0), "glGetActiveAttrib")) {
            if (length != nullptr) *length = 0;
            if (components != nullptr) *components = 0;
            if (type != nullptr) *type = 0;
            if (name.bytes != nullptr) static_cast<char*>(name.bytes)[0] = '\0';
            return;
        }
        function(call.Arg(0), call.Arg(1), size, length, components, type,
                 static_cast<char*>(name.bytes));
    });
    registry.Add("glGetActiveUniform", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, int*, int*, unsigned int*, char*)>(
                "glGetActiveUniform");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(2));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)))
                                       : nullptr;
        int* components =
            call.Arg(4) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(4), sizeof(int))) : nullptr;
        unsigned int* type =
            call.Arg(5) != 0
                ? reinterpret_cast<unsigned int*>(call.Mapped(call.Arg(5), sizeof(unsigned int)))
                : nullptr;
        const Buffer name = GuestBuffer(call, call.Arg(6), static_cast<std::size_t>(size));
        if ((call.Arg(3) != 0 && length == nullptr) ||
            (call.Arg(4) != 0 && components == nullptr) ||
            (call.Arg(5) != 0 && type == nullptr) ||
            !CheckBuffer("glGetActiveUniform", call.Arg(6), name, static_cast<std::size_t>(size))) {
            return;
        }
        if (MissingObject(call, call.Arg(0), "glGetActiveUniform")) {
            if (length != nullptr) *length = 0;
            if (components != nullptr) *components = 0;
            if (type != nullptr) *type = 0;
            if (name.bytes != nullptr) static_cast<char*>(name.bytes)[0] = '\0';
            return;
        }
        function(call.Arg(0), call.Arg(1), size, length, components, type,
                 static_cast<char*>(name.bytes));
        // A render thread was seen re-entering this call and glGetUniformLocation
        // in a tight loop, which is what an enumeration with a bogus bound looks
        // like. Log the start of every enumeration as well as the first few
        // calls, so the beginning of such a loop is not invisible.
        static std::atomic<unsigned> seen{0};
        const unsigned count = seen.fetch_add(1, std::memory_order_relaxed);
        if (count < 8 || call.Arg(1) == 0 || count % (1u << 20) == 0) {
            ARMBAT_LOG_DEBUG("Armbat",
                                "gles: getActiveUniform #%u program=%u index=%u name='%s' length=%d",
                                count, call.Arg(0), call.Arg(1),
                                static_cast<const char*>(name.bytes),
                                length != nullptr ? *length : -1);
        }
    });
    registry.Add("glIsProgram", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsProgram");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glIsShader", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsShader");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });

    // ---- vertex attributes and drawing -------------------------------------

    registry.Add("glVertexAttribPointer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, unsigned char, int, const void*)>(
                "glVertexAttribPointer");
        if (function == nullptr) {
            return;
        }
        const unsigned int index = call.Arg(0);
        const int size = static_cast<int>(call.Arg(1));
        const unsigned int type = call.Arg(2);
        const int stride = static_cast<int>(call.Arg(4));
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        // The driver dereferences the array only at the draw, so the first
        // element is checked here and the range the draw reaches is checked by
        // ValidateDrawArrays.
        const std::size_t element = AttributeElementSize(type);
        const std::size_t first =
            element != 0 && size > 0 ? element * static_cast<std::size_t>(size) : 1;
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(5), buffer, first,
                                        "glVertexAttribPointer", &ok);
        if (!ok) {
            return;
        }
        function(index, size, type, static_cast<unsigned char>(call.Arg(3)), stride, pointer);
    });
    registry.Add("glVertexAttribIPointer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, const void*)>(
                "glVertexAttribIPointer");
        if (function == nullptr) {
            return;
        }
        const unsigned int index = call.Arg(0);
        const int size = static_cast<int>(call.Arg(1));
        const unsigned int type = call.Arg(2);
        const int stride = static_cast<int>(call.Arg(3));
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        const std::size_t element = AttributeElementSize(type);
        const std::size_t first =
            element != 0 && size > 0 ? element * static_cast<std::size_t>(size) : 1;
        bool ok = true;
        void* pointer =
            OffsetOrPointer(call, call.Arg(4), buffer, first, "glVertexAttribIPointer", &ok);
        if (!ok) {
            return;
        }
        function(index, size, type, stride, pointer);
    });
    registry.Add("glEnableVertexAttribArray", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int)>("glEnableVertexAttribArray");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDisableVertexAttribArray", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int)>("glDisableVertexAttribArray");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glVertexAttrib1f", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int, float)>("glVertexAttrib1f");
        if (function != nullptr) function(call.Arg(0), FloatArg(call, 1));
    });
    registry.Add("glVertexAttrib2f", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, float, float)>("glVertexAttrib2f");
        if (function != nullptr) function(call.Arg(0), FloatArg(call, 1), FloatArg(call, 2));
    });
    registry.Add("glVertexAttrib3f", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, float, float, float)>("glVertexAttrib3f");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3));
        }
    });
    registry.Add("glVertexAttrib4f", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, float, float, float, float)>("glVertexAttrib4f");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3),
                     FloatArg(call, 4));
        }
    });
    registry.Add("glVertexAttrib1fv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, const float*)>("glVertexAttrib1fv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(1), 4);
        if (!CheckBuffer("glVertexAttrib1fv", call.Arg(1), values, 4)) {
            return;
        }
        function(call.Arg(0), static_cast<const float*>(values.bytes));
    });
    registry.Add("glVertexAttrib2fv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, const float*)>("glVertexAttrib2fv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(1), 8);
        if (!CheckBuffer("glVertexAttrib2fv", call.Arg(1), values, 8)) {
            return;
        }
        function(call.Arg(0), static_cast<const float*>(values.bytes));
    });
    registry.Add("glVertexAttrib3fv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, const float*)>("glVertexAttrib3fv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(1), 12);
        if (!CheckBuffer("glVertexAttrib3fv", call.Arg(1), values, 12)) {
            return;
        }
        function(call.Arg(0), static_cast<const float*>(values.bytes));
    });
    registry.Add("glVertexAttrib4fv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, const float*)>("glVertexAttrib4fv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(1), 16);
        if (!CheckBuffer("glVertexAttrib4fv", call.Arg(1), values, 16)) {
            return;
        }
        function(call.Arg(0), static_cast<const float*>(values.bytes));
    });
    registry.Add("glGetVertexAttribfv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, float*)>("glGetVertexAttribfv");
        if (function == nullptr) {
            return;
        }
        float* out = reinterpret_cast<float*>(call.Mapped(call.Arg(2), 16));
        if (out == nullptr) {
            RejectBuffer("glGetVertexAttribfv", call.Arg(2), 16);
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });
    registry.Add("glGetVertexAttribiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetVertexAttribiv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), 16));
        if (out == nullptr) {
            RejectBuffer("glGetVertexAttribiv", call.Arg(2), 16);
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });
    registry.Add("glGetVertexAttribPointerv", [&registry](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, void**)>("glGetVertexAttribPointerv");
        static const auto get_attrib =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetVertexAttribiv");
        if (function == nullptr) {
            return;
        }
        std::uint32_t* out = reinterpret_cast<std::uint32_t*>(call.Mapped(call.Arg(2), 4));
        if (out == nullptr) {
            RejectBuffer("glGetVertexAttribPointerv", call.Arg(2), 4);
            return;
        }
        // The host stores a 64-bit pointer here; the guest cell is 32 bits. For an
        // array in a buffer the value is an offset and passes through unchanged,
        // otherwise it is an arena address and has to be rebased.
        void* host = nullptr;
        function(call.Arg(0), call.Arg(1), &host);
        std::uint32_t value = 0;
        if (host != nullptr) {
            int buffer = 0;
            if (get_attrib != nullptr) {
                get_attrib(call.Arg(0), 0x889f /* GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING */,
                           &buffer);
            }
            if (buffer != 0) {
                value = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(host));
            } else {
                value = GuestAddress(registry.Arena(), host);
            }
        }
        const std::uint32_t cell = call.Arg(2);
        call.CopyOut(cell, &value, sizeof(value));
    });
    registry.Add("glDrawArrays", [&registry](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int)>("glDrawArrays");
        if (function == nullptr) {
            return;
        }
        const int first = static_cast<int>(call.Arg(1));
        const int count = static_cast<int>(call.Arg(2));
        if (first < 0 || count < 0) {
            return;
        }
        if (count > 0) {
            const std::uint64_t max_index = static_cast<std::uint64_t>(first) +
                                            static_cast<std::uint64_t>(count - 1);
            const std::vector<ClientArray> arrays = ClientArrays();
            if (!ValidateDrawArrays(call, registry.Arena(), arrays, "glDrawArrays", max_index)) {
                return;
            }
        }
        function(call.Arg(0), first, count);
    });
    registry.Add("glDrawElements", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, const void*)>("glDrawElements");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(1));
        if (count < 0) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8893 /* GL_ELEMENT_ARRAY_BUFFER */);
        const std::size_t index_size = IndexSize(call.Arg(2));
        const std::size_t length =
            index_size != 0 ? static_cast<std::size_t>(count) * index_size : 1;
        bool ok = true;
        void* indices = OffsetOrPointer(call, call.Arg(3), buffer, length, "glDrawElements", &ok);
        if (!ok) {
            return;
        }
        // Client-side attributes are read through the indices, so the largest
        // index the draw can reach bounds the range they have to cover. With an
        // element buffer that is the largest value in the slice of it this draw
        // names; the largest value the buffer ever held is a different number,
        // and using it refuses any draw that reuses a big buffer for a small
        // batch. Without an element buffer the guest's own index array is read.
        const std::vector<ClientArray> arrays =
            count > 0 ? ClientArrays() : std::vector<ClientArray>();
        if (!arrays.empty()) {
            bool bounded = false;
            std::uint64_t max_index = 0;
            if (buffer != 0) {
                bounded = ScanElementSlice(state, buffer, call.Arg(3), count, index_size,
                                           &max_index);
                if (!bounded) {
                    // A slice the container never saw written: fall back to the
                    // upload-time bound, which over-estimates but still guards
                    // the host read.
                    GlesState::IndexMax bounds;
                    bool known = false;
                    {
                        const std::lock_guard lock(state->mutex);
                        const auto found =
                            state->index_max.find(BufferKey(ShareGroup(*state), buffer));
                        if (found != state->index_max.end()) {
                            bounds = found->second;
                            known = true;
                        }
                    }
                    if (known) {
                        max_index = index_size == 1 ? bounds.bytes
                                    : index_size == 2 ? bounds.shorts
                                                      : bounds.words;
                        bounded = true;
                    }
                }
            } else {
                bounded = ScanClientIndices(call, call.Arg(3), count, call.Arg(2), &max_index);
            }
            if (bounded &&
                !ValidateDrawArrays(call, registry.Arena(), arrays, "glDrawElements", max_index)) {
                return;
            }
        }
        function(call.Arg(0), count, call.Arg(2), indices);
    });

    // ---- fixed-function pipeline (GLES 1.x) --------------------------------
    //
    // The guest may ask EGL for a 1.x context; such an engine draws with client
    // arrays and the fixed-function matrix stack instead of shaders. Those
    // entry points exist only in libGLESv1_CM, and their pointer arguments are
    // guest addresses. Leaving them unresolved does not fail loudly: the array
    // stays unset in the driver, and the first glDrawElements reads the vertex
    // array through a null pointer and takes the host process down inside the
    // driver.
    registry.Add("glEnableClientState", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glEnableClientState");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glDisableClientState", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glDisableClientState");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glVertexPointer", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glVertexPointer");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glVertexPointer", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glColorPointer", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glColorPointer");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glColorPointer", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glTexCoordPointer", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glTexCoordPointer");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glTexCoordPointer", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glNormalPointer", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, int, const void*)>("glNormalPointer");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(2), buffer, 1, "glNormalPointer", &ok);
        if (!ok) {
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), pointer);
    });
    registry.Add("glPointSizePointerOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, int, const void*)>("glPointSizePointerOES");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer =
            OffsetOrPointer(call, call.Arg(2), buffer, 1, "glPointSizePointerOES", &ok);
        if (!ok) {
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), pointer);
    });
    // OES_matrix_palette, the skinning path of every GLES1 engine of that era.
    // The Adreno GLES1 driver implements it, but the two pointer setters take
    // guest addresses, so they need the same rebasing as the plain vertex array.
    // Serving them as unknown imports is worse than useless: the array-enabled
    // enum goes through glEnableClientState untouched, so the driver believes
    // the matrix-index array is live while its pointer was never set, and the
    // next draw dereferences it inside the driver and kills the host.
    registry.Add("glMatrixIndexPointerOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glMatrixIndexPointerOES");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer =
            OffsetOrPointer(call, call.Arg(3), buffer, 1, "glMatrixIndexPointerOES", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glWeightPointerOES", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glWeightPointerOES");
        if (function == nullptr) {
            return;
        }
        const std::uint32_t buffer = BoundBuffer(0x8892 /* GL_ARRAY_BUFFER */);
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glWeightPointerOES", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glCurrentPaletteMatrixOES", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glCurrentPaletteMatrixOES");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glLoadPaletteFromModelViewMatrixOES", [](HleCall&) {
        static const auto function = Gl1<void (*)()>("glLoadPaletteFromModelViewMatrixOES");
        if (function != nullptr) {
            function();
        }
    });
    registry.Add("glMatrixMode", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glMatrixMode");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glPushMatrix", [](HleCall&) {
        static const auto function = Gl1<void (*)()>("glPushMatrix");
        if (function != nullptr) {
            function();
        }
    });
    registry.Add("glPopMatrix", [](HleCall&) {
        static const auto function = Gl1<void (*)()>("glPopMatrix");
        if (function != nullptr) {
            function();
        }
    });
    registry.Add("glTranslatef", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float, float, float)>("glTranslatef");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2));
        }
    });
    registry.Add("glRotatef", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float, float, float, float)>("glRotatef");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3));
        }
    });
    registry.Add("glScalef", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float, float, float)>("glScalef");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2));
        }
    });

    // ---- the rest of the fixed-function state ------------------------------
    //
    // A GLES 1.x engine sets up its pipeline with many small state calls between
    // draws: the projection matrix, the texture environment, fog, the colour of
    // the geometry that follows. An entry point that has no stub is not an error
    // the guest can see -- the platform answers zero and the call vanishes -- so
    // a missing glLoadIdentity/glOrthof pair leaves the projection wherever the
    // previous frame left it and the engine draws its next screen in clip space:
    // the window fills with garbage instead of failing. The whole ES 1.1
    // fixed-function surface is forwarded for that reason.
    registry.Add("glLoadIdentity", [](HleCall&) {
        static const auto function = Gl1<void (*)()>("glLoadIdentity");
        if (function != nullptr) {
            function();
        }
    });
    registry.Add("glLoadMatrixf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(const float*)>("glLoadMatrixf");
        const float* values = ArrayArg<float, 16>(call, call.Arg(0), "glLoadMatrixf");
        if (function != nullptr && values != nullptr) {
            function(values);
        }
    });
    registry.Add("glLoadMatrixx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(const int*)>("glLoadMatrixx");
        const int* values = ArrayArg<int, 16>(call, call.Arg(0), "glLoadMatrixx");
        if (function != nullptr && values != nullptr) {
            function(values);
        }
    });
    registry.Add("glMultMatrixf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(const float*)>("glMultMatrixf");
        const float* values = ArrayArg<float, 16>(call, call.Arg(0), "glMultMatrixf");
        if (function != nullptr && values != nullptr) {
            function(values);
        }
    });
    registry.Add("glMultMatrixx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(const int*)>("glMultMatrixx");
        const int* values = ArrayArg<int, 16>(call, call.Arg(0), "glMultMatrixx");
        if (function != nullptr && values != nullptr) {
            function(values);
        }
    });
    registry.Add("glOrthof", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(float, float, float, float, float, float)>("glOrthof");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3),
                     FloatArg(call, 4), FloatArg(call, 5));
        }
    });
    registry.Add("glOrthox", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, int, int, int, int, int)>("glOrthox");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                     static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)));
        }
    });
    registry.Add("glFrustumf", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(float, float, float, float, float, float)>("glFrustumf");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3),
                     FloatArg(call, 4), FloatArg(call, 5));
        }
    });
    registry.Add("glFrustumx", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, int, int, int, int, int)>("glFrustumx");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                     static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)));
        }
    });
    registry.Add("glTranslatex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int)>("glTranslatex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glScalex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int)>("glScalex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glRotatex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int, int)>("glRotatex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glColor4f", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float, float, float, float)>("glColor4f");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3));
        }
    });
    registry.Add("glColor4x", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int, int)>("glColor4x");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glColor4ub", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)>(
                "glColor4ub");
        if (function != nullptr) {
            function(static_cast<unsigned char>(call.Arg(0)),
                     static_cast<unsigned char>(call.Arg(1)),
                     static_cast<unsigned char>(call.Arg(2)),
                     static_cast<unsigned char>(call.Arg(3)));
        }
    });
    registry.Add("glNormal3f", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float, float, float)>("glNormal3f");
        if (function != nullptr) {
            function(FloatArg(call, 0), FloatArg(call, 1), FloatArg(call, 2));
        }
    });
    registry.Add("glNormal3x", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int, int)>("glNormal3x");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glShadeModel", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glShadeModel");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glAlphaFunc", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, float)>("glAlphaFunc");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1));
        }
    });
    registry.Add("glAlphaFuncx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int)>("glAlphaFuncx");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glFogf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, float)>("glFogf");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1));
        }
    });
    registry.Add("glFogx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int)>("glFogx");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glFogfv", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const float*)>("glFogfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(1), "glFogfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glFogxv", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const int*)>("glFogxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(1), "glFogxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glLightModelf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, float)>("glLightModelf");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1));
        }
    });
    registry.Add("glLightModelx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int)>("glLightModelx");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glLightModelfv", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const float*)>("glLightModelfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(1), "glLightModelfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glLightModelxv", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const int*)>("glLightModelxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(1), "glLightModelxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glLightf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, unsigned int, float)>("glLightf");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), FloatArg(call, 2));
        }
    });
    registry.Add("glLightx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, unsigned int, int)>("glLightx");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glLightfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const float*)>("glLightfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(2), "glLightfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glLightxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glLightxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glLightxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glMaterialf", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float)>("glMaterialf");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), FloatArg(call, 2));
        }
    });
    registry.Add("glMaterialx", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glMaterialx");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glMaterialfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const float*)>("glMaterialfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(2), "glMaterialfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glMaterialxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glMaterialxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glMaterialxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glTexEnvi", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glTexEnvi");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexEnvf", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float)>("glTexEnvf");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), FloatArg(call, 2));
        }
    });
    registry.Add("glTexEnvx", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glTexEnvx");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexEnvfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const float*)>("glTexEnvfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(2), "glTexEnvfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glTexEnvxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glTexEnvxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glTexEnvxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glTexEnviv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glTexEnviv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glTexEnviv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glTexGeni", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glTexGeni");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexGenf", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float)>("glTexGenf");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), FloatArg(call, 2));
        }
    });
    registry.Add("glTexGenx", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glTexGenx");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexGenfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const float*)>("glTexGenfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(2), "glTexGenfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glTexGenxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glTexGenxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glTexGenxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glClientActiveTexture", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glClientActiveTexture");
        if (function != nullptr) {
            function(call.Arg(0));
        }
    });
    registry.Add("glMultiTexCoord4f", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, float, float, float, float)>("glMultiTexCoord4f");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1), FloatArg(call, 2), FloatArg(call, 3),
                     FloatArg(call, 4));
        }
    });
    registry.Add("glMultiTexCoord4x", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, int, int, int, int)>("glMultiTexCoord4x");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
        }
    });
    registry.Add("glPointSize", [](HleCall& call) {
        static const auto function = Gl1<void (*)(float)>("glPointSize");
        if (function != nullptr) {
            function(FloatArg(call, 0));
        }
    });
    registry.Add("glPointSizex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int)>("glPointSizex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)));
        }
    });
    registry.Add("glPointParameterf", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, float)>("glPointParameterf");
        if (function != nullptr) {
            function(call.Arg(0), FloatArg(call, 1));
        }
    });
    registry.Add("glPointParameterfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, const float*)>("glPointParameterfv");
        const float* values = ArrayArg<float, 4>(call, call.Arg(1), "glPointParameterfv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glPointParameterx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int)>("glPointParameterx");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glPointParameterxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, const int*)>("glPointParameterxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(1), "glPointParameterxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glClipPlanef", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const float*)>("glClipPlanef");
        const float* values = ArrayArg<float, 4>(call, call.Arg(1), "glClipPlanef");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glClipPlanex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, const int*)>("glClipPlanex");
        const int* values = ArrayArg<int, 4>(call, call.Arg(1), "glClipPlanex");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), values);
        }
    });
    registry.Add("glDepthRangex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int, int)>("glDepthRangex");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glClearDepthx", [](HleCall& call) {
        static const auto function = Gl1<void (*)(int)>("glClearDepthx");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)));
        }
    });

    // ---- uniforms ----------------------------------------------------------

    registry.Add("glUniform1i", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int)>("glUniform1i");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)));
        }
    });
    registry.Add("glUniform2i", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int, int)>("glUniform2i");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glUniform3i", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int, int, int)>("glUniform3i");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glUniform4i", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, int, int, int, int)>("glUniform4i");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                     static_cast<int>(call.Arg(4)));
        }
    });
    registry.Add("glUniform1f", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, float)>("glUniform1f");
        if (function != nullptr) function(static_cast<int>(call.Arg(0)), FloatArg(call, 1));
    });
    registry.Add("glUniform2f", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, float, float)>("glUniform2f");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), FloatArg(call, 1), FloatArg(call, 2));
        }
    });
    registry.Add("glUniform3f", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, float, float, float)>("glUniform3f");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), FloatArg(call, 1), FloatArg(call, 2),
                     FloatArg(call, 3));
        }
    });
    registry.Add("glUniform4f", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, float, float, float, float)>("glUniform4f");
        if (function != nullptr) {
            function(static_cast<int>(call.Arg(0)), FloatArg(call, 1), FloatArg(call, 2),
                     FloatArg(call, 3), FloatArg(call, 4));
        }
    });
    // Array uniforms: count is the number of vectors the guest promised, and the
    // driver reads count * components floats.
    const auto uniform_vector = [&registry](const char* name, std::size_t components) {
        using Function = void (*)(int, int, const float*);
        const Function function = Gl<Function>(name);  // resolved once, at registration
        registry.Add(name, [name, function, components](HleCall& call) {
            if (function == nullptr) {
                return;
            }
            const int count = static_cast<int>(call.Arg(1));
            if (count < 0 || count > 65536) {
                return;
            }
            const std::size_t length = static_cast<std::size_t>(count) * components * sizeof(float);
            const Buffer values = GuestBuffer(call, call.Arg(2), length);
            if (!CheckBuffer(name, call.Arg(2), values, length)) {
                return;
            }
            function(static_cast<int>(call.Arg(0)), count,
                     static_cast<const float*>(values.bytes));
        });
    };
    uniform_vector("glUniform1fv", 1);
    uniform_vector("glUniform2fv", 2);
    uniform_vector("glUniform3fv", 3);
    uniform_vector("glUniform4fv", 4);
    const auto uniform_int_vector = [&registry](const char* name, std::size_t components) {
        using Function = void (*)(int, int, const int*);
        const Function function = Gl<Function>(name);  // resolved once, at registration
        registry.Add(name, [name, function, components](HleCall& call) {
            if (function == nullptr) {
                return;
            }
            const int count = static_cast<int>(call.Arg(1));
            if (count < 0 || count > 65536) {
                return;
            }
            const std::size_t length = static_cast<std::size_t>(count) * components * sizeof(int);
            const Buffer values = GuestBuffer(call, call.Arg(2), length);
            if (!CheckBuffer(name, call.Arg(2), values, length)) {
                return;
            }
            function(static_cast<int>(call.Arg(0)), count,
                     static_cast<const int*>(values.bytes));
        });
    };
    uniform_int_vector("glUniform1iv", 1);
    uniform_int_vector("glUniform2iv", 2);
    uniform_int_vector("glUniform3iv", 3);
    uniform_int_vector("glUniform4iv", 4);
    const auto uniform_matrix = [&registry](const char* name, std::size_t edge) {
        using Function = void (*)(int, int, unsigned char, const float*);
        const Function function = Gl<Function>(name);  // resolved once, at registration
        registry.Add(name, [name, function, edge](HleCall& call) {
            if (function == nullptr) {
                return;
            }
            const int count = static_cast<int>(call.Arg(1));
            if (count < 0 || count > 65536) {
                return;
            }
            const std::size_t length =
                static_cast<std::size_t>(count) * edge * edge * sizeof(float);
            const Buffer values = GuestBuffer(call, call.Arg(3), length);
            if (!CheckBuffer(name, call.Arg(3), values, length)) {
                return;
            }
            function(static_cast<int>(call.Arg(0)), count,
                     static_cast<unsigned char>(call.Arg(2)),
                     static_cast<const float*>(values.bytes));
        });
    };
    uniform_matrix("glUniformMatrix2fv", 2);
    uniform_matrix("glUniformMatrix3fv", 3);
    uniform_matrix("glUniformMatrix4fv", 4);
    registry.Add("glGetUniformfv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, float*)>("glGetUniformfv");
        if (function == nullptr) {
            return;
        }
        // A uniform is at most a mat4 here; the arena commits whole pages, so a
        // 16-float window is a safe upper bound for the range check.
        float* out = reinterpret_cast<float*>(call.Mapped(call.Arg(2), 16 * sizeof(float)));
        if (out == nullptr) {
            RejectBuffer("glGetUniformfv", call.Arg(2), 16 * sizeof(float));
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), out);
    });
    registry.Add("glGetUniformiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int*)>("glGetUniformiv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), 16 * sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetUniformiv", call.Arg(2), 16 * sizeof(int));
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), out);
    });

    // ---- textures ----------------------------------------------------------

    registry.Add("glGenTextures", [](HleCall& call) {
        static const auto function = Gl<void (*)(int, unsigned int*)>("glGenTextures");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenTextures", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteTextures", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, const unsigned int*)>("glDeleteTextures");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteTextures", call.Arg(1), names, length, count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    registry.Add("glBindTexture", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glActiveTexture", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glActiveTexture");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glTexImage2D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                        const void*)>("glTexImage2D");
        if (function == nullptr) {
            return;
        }
        PixelStore store;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
        }
        const std::uint32_t unpack_buffer =
            BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */);
        const std::size_t length =
            ImageSize(call.Arg(3), call.Arg(4), call.Arg(6), call.Arg(7), store.alignment,
                      store.row_length, store.skip_rows, store.skip_pixels);
        const std::size_t checked = length != 0 ? length : 1;
        void* pixels = nullptr;
        if (unpack_buffer != 0) {
            // A bound pixel-unpack buffer turns the argument into an offset; the
            // bytes are already on the GPU and no guest memory is involved.
            pixels = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(8)));
        } else {
            StagedRead staged(registry, call, call.Arg(8), checked);
            if (!staged.ok()) {
                RejectBuffer("glTexImage2D", call.Arg(8), checked);
                return;
            }
            pixels = staged.bytes();
            function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                     static_cast<int>(call.Arg(5)), call.Arg(6), call.Arg(7), pixels);
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)), call.Arg(6), call.Arg(7), pixels);
    });
    registry.Add("glTexSubImage2D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                        const void*)>("glTexSubImage2D");
        if (function == nullptr) {
            return;
        }
        PixelStore store;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
        }
        const std::uint32_t unpack_buffer =
            BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */);
        // glTexSubImage2D(target, level, xoffset, yoffset, width, height, format,
        // type, pixels): the size of the source image comes from width and
        // height, which sit two slots later than in glTexImage2D.
        const std::size_t length =
            ImageSize(call.Arg(4), call.Arg(5), call.Arg(6), call.Arg(7), store.alignment,
                      store.row_length, store.skip_rows, store.skip_pixels);
        const std::size_t checked = length != 0 ? length : 1;
        void* pixels = nullptr;
        if (unpack_buffer != 0) {
            pixels = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(8)));
        } else {
            // The upload is still served when the range does not fit one mapped
            // run: a sub-rectangle of an atlas, or the tail of a buffer the guest
            // allocated flat, holds the pixels the guest meant to send. The
            // driver only ever reads the staged copy, never the guest range.
            StagedRead staged(registry, call, call.Arg(8), checked);
            if (!staged.ok()) {
                RejectBuffer("glTexSubImage2D", call.Arg(8), checked);
                return;
            }
            pixels = staged.bytes();
            function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                     static_cast<int>(call.Arg(5)), call.Arg(6), call.Arg(7), pixels);
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)), call.Arg(6), call.Arg(7), pixels);
    });
    // ---- ES 3.0 texture storage and framebuffer ---------------------------
    // The host driver is ES 3.x and reports that even for the ES 2.0 context the
    // guest asks for. Engines read the version string and therefore reach these
    // calls; forward them so the renderer sees the same surface as on a device.
    registry.Add("glTexStorage2D", [](HleCall& call) {
        using Function = void (*)(unsigned int, int, unsigned int, int, int);
        const unsigned target = call.Arg(0);
        const unsigned format = StorageFormat(call.Arg(2));
        Function function = nullptr;
        if (DriverContextVersion() >= 3) {
            static const auto core = Gl<Function>("glTexStorage2D");
            function = core;
        }
        if (function == nullptr && DriverHasExtension("GL_EXT_texture_storage") &&
            IsCoreStorageTarget2D(target) && IsCoreStorageFormat(format)) {
            static const auto ext = GlExtension<Function>("glTexStorage2DEXT");
            function = ext;
        }
        if (function == nullptr) return;
        function(target, static_cast<int>(call.Arg(1)), format,
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
    });
    registry.Add("glTexStorage2DEXT", [](HleCall& call) {
        using Function = void (*)(unsigned int, int, unsigned int, int, int);
        const unsigned target = call.Arg(0);
        const unsigned format = StorageFormat(call.Arg(2));
        Function function = nullptr;
        if (DriverHasExtension("GL_EXT_texture_storage")) {
            static const auto ext = GlExtension<Function>("glTexStorage2DEXT");
            function = ext;
        }
        if (function == nullptr && DriverContextVersion() >= 3 &&
            IsCoreStorageTarget2D(target) && IsCoreStorageFormat(format)) {
            static const auto core = Gl<Function>("glTexStorage2D");
            function = core;
        }
        if (function == nullptr) return;
        function(target, static_cast<int>(call.Arg(1)), format,
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
    });
    registry.Add("glTexStorage3D", [](HleCall& call) {
        using Function = void (*)(unsigned int, int, unsigned int, int, int, int);
        const unsigned target = call.Arg(0);
        const unsigned format = call.Arg(2);
        Function function = nullptr;
        if (DriverContextVersion() >= 3) {
            static const auto core = Gl<Function>("glTexStorage3D");
            function = core;
        }
        if (function == nullptr && IsCoreStorageTarget3D(target) &&
            IsCoreStorageFormat(format) && HasTextureStorage3DExtension()) {
            static const auto ext = GlExtension<Function>("glTexStorage3DEXT");
            function = ext;
        }
        if (function == nullptr) return;
        function(target, static_cast<int>(call.Arg(1)), format,
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)));
    });
    registry.Add("glTexStorage3DEXT", [](HleCall& call) {
        using Function = void (*)(unsigned int, int, unsigned int, int, int, int);
        const unsigned target = call.Arg(0);
        const unsigned format = call.Arg(2);
        Function function = nullptr;
        if (HasTextureStorage3DExtension()) {
            static const auto ext = GlExtension<Function>("glTexStorage3DEXT");
            function = ext;
        }
        if (function == nullptr && DriverContextVersion() >= 3 &&
            IsCoreStorageTarget3D(target) && IsCoreStorageFormat(format)) {
            static const auto core = Gl<Function>("glTexStorage3D");
            function = core;
        }
        if (function == nullptr) return;
        function(target, static_cast<int>(call.Arg(1)), format,
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)));
    });
    registry.Add("glTexImage3D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, unsigned int,
                        unsigned int, const void*)>("glTexImage3D");
        if (function == nullptr) return;
        PixelStore store;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
        }
        const std::uint32_t unpack_buffer =
            BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */);
        const std::size_t length =
            ImageSize3D(call.Arg(3), call.Arg(4), call.Arg(5), call.Arg(7), call.Arg(8),
                        store.alignment, store.row_length, store.skip_rows, store.skip_pixels,
                        store.image_height, store.skip_images);
        const std::size_t checked = length != 0 ? length : 1;
        void* pixels = nullptr;
        if (unpack_buffer != 0) {
            pixels = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(9)));
        } else {
            StagedRead staged(registry, call, call.Arg(9), checked);
            if (!staged.ok()) {
                RejectBuffer("glTexImage3D", call.Arg(9), checked);
                return;
            }
            pixels = staged.bytes();
            function(call.Arg(0), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                     static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                     static_cast<int>(call.Arg(6)), call.Arg(7), call.Arg(8), pixels);
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                 static_cast<int>(call.Arg(6)), call.Arg(7), call.Arg(8), pixels);
    });
    registry.Add("glTexSubImage3D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, int, unsigned int,
                        unsigned int, const void*)>("glTexSubImage3D");
        if (function == nullptr) return;
        PixelStore store;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
        }
        const std::uint32_t unpack_buffer =
            BoundPixelBuffer(0x88ec /* GL_PIXEL_UNPACK_BUFFER */);
        const std::size_t length =
            ImageSize3D(call.Arg(5), call.Arg(6), call.Arg(7), call.Arg(8), call.Arg(9),
                        store.alignment, store.row_length, store.skip_rows, store.skip_pixels,
                        store.image_height, store.skip_images);
        const std::size_t checked = length != 0 ? length : 1;
        void* pixels = nullptr;
        if (unpack_buffer != 0) {
            pixels = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(10)));
        } else {
            StagedRead staged(registry, call, call.Arg(10), checked);
            if (!staged.ok()) {
                RejectBuffer("glTexSubImage3D", call.Arg(10), checked);
                return;
            }
            pixels = staged.bytes();
            function(call.Arg(0), static_cast<int>(call.Arg(1)),
                     static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                     static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                     static_cast<int>(call.Arg(6)), static_cast<int>(call.Arg(7)),
                     call.Arg(8), call.Arg(9), pixels);
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                 static_cast<int>(call.Arg(6)), static_cast<int>(call.Arg(7)),
                 call.Arg(8), call.Arg(9), pixels);
    });
    registry.Add("glCompressedTexImage3D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int, int, int, int,
                        const void*)>("glCompressedTexImage3D");
        if (function == nullptr) return;
        const int size = static_cast<int>(call.Arg(7));
        if (size < 0) return;
        const UploadPixels data(registry, call, state, call.Arg(8),
                                static_cast<std::size_t>(size), "glCompressedTexImage3D");
        if (!data.ok()) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)), static_cast<int>(call.Arg(6)), size,
                 data.bytes());
    });
    registry.Add("glCompressedTexSubImage3D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, int, unsigned int,
                        int, const void*)>("glCompressedTexSubImage3D");
        if (function == nullptr) return;
        const int size = static_cast<int>(call.Arg(9));
        if (size < 0) return;
        const UploadPixels data(registry, call, state, call.Arg(10),
                                static_cast<std::size_t>(size), "glCompressedTexSubImage3D");
        if (!data.ok()) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                 static_cast<int>(call.Arg(6)), static_cast<int>(call.Arg(7)),
                 call.Arg(8), size, data.bytes());
    });
    registry.Add("glCopyTexSubImage3D", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, int, int)>(
                "glCopyTexSubImage3D");
        if (function == nullptr) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                 static_cast<int>(call.Arg(6)), static_cast<int>(call.Arg(7)),
                 static_cast<int>(call.Arg(8)));
    });
    registry.Add("glFramebufferTextureLayer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, int, int)>(
                "glFramebufferTextureLayer");
        if (function == nullptr) return;
        function(call.Arg(0), call.Arg(1), call.Arg(2), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)));
    });
    registry.Add("glRenderbufferStorageMultisample", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int)>(
                "glRenderbufferStorageMultisample");
        if (function == nullptr) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
    });
    registry.Add("glBlitFramebuffer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, int, int, int, int, int, int, int, unsigned int,
                        unsigned int)>("glBlitFramebuffer");
        if (function == nullptr) return;
        function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                 static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                 static_cast<int>(call.Arg(6)), static_cast<int>(call.Arg(7)),
                 call.Arg(8), call.Arg(9));
    });
    registry.Add("glDrawBuffers", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, const unsigned int*)>("glDrawBuffers");
        if (function == nullptr) return;
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0) return;
        const Buffer buffers =
            GuestBuffer(call, call.Arg(1), static_cast<std::size_t>(count) * sizeof(unsigned));
        if (!RequireArray("glDrawBuffers", call.Arg(1), buffers,
                          static_cast<std::size_t>(count) * sizeof(unsigned), count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(buffers.bytes));
    });
    // GL_EXT_discard_framebuffer / ES 3.0 invalidation is only advisory: the driver
    // is allowed to throw the contents of the listed attachments away. An engine
    // passes it for a target it will not read again, but the container sits between
    // the engine and the driver and cannot prove that. Unity 5.3 draws its frame
    // into its own target, invalidates it, and composites from that very target in
    // the same frame; forwarding the hint let the driver drop exactly the pixels the
    // composite samples, and the window presented black while every draw counter
    // looked healthy. Keeping the contents costs one tile write-back per target and
    // is always correct.
    registry.Add("glInvalidateFramebuffer", [](HleCall&) {
        // Deliberately does nothing; see the comment above.
    });
    registry.Add("glInvalidateSubFramebuffer", [](HleCall&) {
        // Same as glInvalidateFramebuffer above: advisory, and unsafe to honour.
    });
    // ---- GL sync objects --------------------------------------------------
    //
    // A GLsync is a driver pointer that the guest keeps in its own structures and
    // hands back, so it never sees the pointer itself: the handle table turns it
    // into an index and every call that takes a sync translates it back. The
    // calls are rare here (one capability probe at startup), but a fence the
    // driver was never told about is a fence that never flushes anything.
    registry.Add("glFenceSync", [](HleCall& call) {
        static const auto function = Gl<void* (*)(unsigned int, unsigned int)>("glFenceSync");
        if (function == nullptr) {
            call.Return(0);
            return;
        }
        call.Return(armbat::RegisterHostHandle(function(call.Arg(0), call.Arg(1))));
    });
    registry.Add("glClientWaitSync", [](HleCall& call) {
        static const auto function =
            Gl<unsigned int (*)(void*, unsigned int, std::uint64_t)>("glClientWaitSync");
        void* sync = armbat::LookupHostHandle(call.Arg(0));
        if (function == nullptr || sync == nullptr) {
            call.Return(0x911a);  // GL_ALREADY_SIGNALED: there is no fence to wait for
            return;
        }
        // GLuint64 arrives as an aligned register pair, low word first.
        const std::uint64_t timeout = static_cast<std::uint64_t>(call.Arg(2)) |
                                      (static_cast<std::uint64_t>(call.Arg(3)) << 32);
        call.Return(function(sync, call.Arg(1), timeout));
    });
    registry.Add("glWaitSync", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(void*, unsigned int, std::uint64_t)>("glWaitSync");
        void* sync = armbat::LookupHostHandle(call.Arg(0));
        if (function == nullptr || sync == nullptr) {
            return;
        }
        const std::uint64_t timeout = static_cast<std::uint64_t>(call.Arg(2)) |
                                      (static_cast<std::uint64_t>(call.Arg(3)) << 32);
        function(sync, call.Arg(1), timeout);
    });
    registry.Add("glDeleteSync", [](HleCall& call) {
        static const auto function = Gl<void (*)(void*)>("glDeleteSync");
        void* sync = armbat::LookupHostHandle(call.Arg(0));
        if (function != nullptr && sync != nullptr) {
            function(sync);
        }
    });
    registry.Add("glIsSync", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(void*)>("glIsSync");
        void* sync = armbat::LookupHostHandle(call.Arg(0));
        call.Return(function != nullptr && sync != nullptr ? function(sync) : 0);
    });
    registry.Add("glGetSynciv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(void*, unsigned int, int, int*, int*)>("glGetSynciv");
        void* sync = armbat::LookupHostHandle(call.Arg(0));
        if (function == nullptr || sync == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(2));
        if (size < 0) {
            return;
        }
        int* length =
            call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)))
                             : nullptr;
        const std::size_t values_length =
            sizeof(int) * static_cast<std::size_t>(size != 0 ? size : 1);
        int* values = call.Arg(4) != 0
                          ? reinterpret_cast<int*>(call.Mapped(call.Arg(4), values_length))
                          : nullptr;
        function(sync, call.Arg(1), size, length, values);
    });
    registry.Add("glGetInternalformativ", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, int, int*)>(
                "glGetInternalformativ");
        if (function == nullptr) return;
        const int count = static_cast<int>(call.Arg(3));
        if (count < 0) return;
        int* out = reinterpret_cast<int*>(
            call.Mapped(call.Arg(4), static_cast<std::size_t>(count) * sizeof(int)));
        if (count > 0 && out == nullptr) {
            RejectBuffer("glGetInternalformativ", call.Arg(4),
                         static_cast<std::size_t>(count) * sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), call.Arg(2), count, out);
    });
    registry.Add("glClearBufferfv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const float*)>("glClearBufferfv");
        if (function == nullptr) return;
        const Buffer value = GuestBuffer(call, call.Arg(2), 4 * sizeof(float));
        if (!CheckBuffer("glClearBufferfv", call.Arg(2), value, 4 * sizeof(float))) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<const float*>(value.bytes));
    });
    registry.Add("glClearBufferiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const int*)>("glClearBufferiv");
        if (function == nullptr) return;
        const Buffer value = GuestBuffer(call, call.Arg(2), 4 * sizeof(int));
        if (!CheckBuffer("glClearBufferiv", call.Arg(2), value, 4 * sizeof(int))) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<const int*>(value.bytes));
    });
    registry.Add("glClearBufferuiv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const unsigned int*)>("glClearBufferuiv");
        if (function == nullptr) return;
        const Buffer value = GuestBuffer(call, call.Arg(2), 4 * sizeof(unsigned));
        if (!CheckBuffer("glClearBufferuiv", call.Arg(2), value, 4 * sizeof(unsigned))) {
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)),
                 static_cast<const unsigned int*>(value.bytes));
    });
    registry.Add("glClearBufferfi", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, float, int)>("glClearBufferfi");
        if (function == nullptr) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)), FloatArg(call, 2),
                 static_cast<int>(call.Arg(3)));
    });
    registry.Add("glCompressedTexImage2D", [&registry, state](HleCall& call) {
        const int size = static_cast<int>(call.Arg(6));
        if (size < 0) {
            return;
        }
        const UploadPixels data(registry, call, state, call.Arg(7),
                                static_cast<std::size_t>(size), "glCompressedTexImage2D");
        if (!data.ok()) {
            return;
        }
        // ETC1 and PVRTC are decoded by the container: an old engine ships
        // compressed pages, and a newer GPU is not required to accept them. The
        // advertised names are true because these paths exist, not because
        // Android promises them.
        // With a pixel unpack buffer bound the argument is an offset inside that
        // buffer object, not a pointer into guest memory. The bytes are read back
        // rather than handed to the driver: a texture needs one representation
        // for its whole life, and an uncompressed update into compressed storage
        // (or the reverse) is not something a driver has to accept.
        const unsigned format = static_cast<unsigned>(call.Arg(2));
        const bool is_etc1 = format == kEtc1Rgb8Oes;
        const bool is_pvrtc = IsPvrtcFormat(format);
        const bool is_s3tc = IsDecodedS3tcFormat(format);
        if (is_etc1 || is_pvrtc || is_s3tc) {
            std::vector<unsigned char> staged;
            const void* source = data.bytes();
            if (!data.cpu()) {
                staged.resize(static_cast<std::size_t>(size));
                if (!ReadBackRange(0x88ec /* GL_PIXEL_UNPACK_BUFFER */,
                                   static_cast<std::intptr_t>(call.Arg(7)),
                                   static_cast<std::intptr_t>(size), staged.data())) {
                    return;
                }
                source = staged.data();
            }
            const int width = static_cast<int>(call.Arg(3));
            const int height = static_cast<int>(call.Arg(4));
            const std::vector<unsigned char> pixels =
                is_etc1 ? DecodeEtc1(source, static_cast<std::size_t>(size), width, height)
                : is_s3tc
                    ? DecodeS3tcTexture(source, static_cast<std::size_t>(size), width, height,
                                        format)
                    : DecodePvrtcTexture(source, static_cast<std::size_t>(size), width, height,
                                             format);
            static const auto upload =
                Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                            const void*)>("glTexImage2D");
            // ETC1 is advertised on GLES 1.x too, and there the entry point lives
            // in libGLESv1_CM: resolving it through the ES 2 library is a bet on
            // how the driver exports its symbols.
            static const auto upload_legacy =
                Gl1<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                             const void*)>("glTexImage2D");
            const auto upload_fn = CurrentContextVersion() == 1 ? upload_legacy : upload;
            if (pixels.empty() || upload_fn == nullptr) {
                return;
            }
            // The decode is tightly packed; whatever unpack state the guest left
            // behind is not its layout.
            const TightUnpack tight(state);
            upload_fn(call.Arg(0), static_cast<int>(call.Arg(1)), 0x1908 /* GL_RGBA */,
                      static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)), 0,
                      0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, pixels.data());
            return;
        }
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int, int, int, const void*)>(
                "glCompressedTexImage2D");
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)), size, data.bytes());
    });
    registry.Add("glCompressedTexSubImage2D", [&registry, state](HleCall& call) {
        const int size = static_cast<int>(call.Arg(7));
        if (size < 0) {
            return;
        }
        const UploadPixels data(registry, call, state, call.Arg(8),
                                static_cast<std::size_t>(size), "glCompressedTexSubImage2D");
        if (!data.ok()) {
            return;
        }
        // Same decode as glCompressedTexImage2D, uploaded as a rectangle: the
        // sub-image stride is its own width because compressed blocks start at
        // its origin. A call that addresses a pixel unpack buffer is read back
        // for the same reason as the image call above.
        const unsigned format = static_cast<unsigned>(call.Arg(6));
        const bool is_etc1 = format == kEtc1Rgb8Oes;
        const bool is_pvrtc = IsPvrtcFormat(format);
        const bool is_s3tc = IsDecodedS3tcFormat(format);
        if (is_etc1 || is_pvrtc || is_s3tc) {
            std::vector<unsigned char> staged;
            const void* source = data.bytes();
            if (!data.cpu()) {
                staged.resize(static_cast<std::size_t>(size));
                if (!ReadBackRange(0x88ec /* GL_PIXEL_UNPACK_BUFFER */,
                                   static_cast<std::intptr_t>(call.Arg(8)),
                                   static_cast<std::intptr_t>(size), staged.data())) {
                    return;
                }
                source = staged.data();
            }
            const int width = static_cast<int>(call.Arg(4));
            const int height = static_cast<int>(call.Arg(5));
            const std::vector<unsigned char> pixels =
                is_etc1 ? DecodeEtc1(source, static_cast<std::size_t>(size), width, height)
                : is_s3tc
                    ? DecodeS3tcTexture(source, static_cast<std::size_t>(size), width, height,
                                        format)
                    : DecodePvrtcTexture(source, static_cast<std::size_t>(size), width, height,
                                             format);
            static const auto upload =
                Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                            const void*)>("glTexSubImage2D");
            static const auto upload_legacy =
                Gl1<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                             const void*)>("glTexSubImage2D");
            const auto upload_fn = CurrentContextVersion() == 1 ? upload_legacy : upload;
            if (pixels.empty() || upload_fn == nullptr) {
                return;
            }
            const TightUnpack tight(state);
            upload_fn(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                      static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                      static_cast<int>(call.Arg(5)), 0x1908 /* GL_RGBA */,
                      0x1401 /* GL_UNSIGNED_BYTE */, pixels.data());
            return;
        }
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, int, const void*)>(
                "glCompressedTexSubImage2D");
        if (function == nullptr) {
            return;
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)), call.Arg(6), size, data.bytes());
    });
    registry.Add("glCopyTexImage2D", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int, int, int)>("glCopyTexImage2D");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                     static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                     static_cast<int>(call.Arg(5)), static_cast<int>(call.Arg(6)));
        }
    });
    registry.Add("glCopyTexSubImage2D", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, int)>("glCopyTexSubImage2D");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                     static_cast<int>(call.Arg(5)), static_cast<int>(call.Arg(6)),
                     static_cast<int>(call.Arg(7)));
        }
    });
    registry.Add("glTexParameteri", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int)>("glTexParameteri");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexParameterf", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, float)>("glTexParameterf");
        if (function != nullptr) function(call.Arg(0), call.Arg(1), FloatArg(call, 2));
    });
    registry.Add("glTexParameterfv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, const float*)>("glTexParameterfv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(2), 4 * sizeof(float));
        if (!CheckBuffer("glTexParameterfv", call.Arg(2), values, 4 * sizeof(float))) {
            return;
        }
        function(call.Arg(0), call.Arg(1), static_cast<const float*>(values.bytes));
    });
    registry.Add("glTexParameteriv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, const int*)>("glTexParameteriv");
        if (function == nullptr) {
            return;
        }
        const Buffer values = GuestBuffer(call, call.Arg(2), 4 * sizeof(int));
        if (!CheckBuffer("glTexParameteriv", call.Arg(2), values, 4 * sizeof(int))) {
            return;
        }
        function(call.Arg(0), call.Arg(1), static_cast<const int*>(values.bytes));
    });
    // The fixed-point twin of glTexParameterf. It is not a formatting variant:
    // the driver keeps the filter and wrap modes as real texture state, and a
    // dropped call leaves GL_NEAREST_MIPMAP_LINEAR behind. A title that uploads
    // only level 0 then owns a complete-less texture and samples black.
    registry.Add("glTexParameterx", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int)>("glTexParameterx");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)));
        }
    });
    registry.Add("glTexParameterxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, const int*)>("glTexParameterxv");
        const int* values = ArrayArg<int, 4>(call, call.Arg(2), "glTexParameterxv");
        if (function != nullptr && values != nullptr) {
            function(call.Arg(0), call.Arg(1), values);
        }
    });
    registry.Add("glGetTexParameterxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetTexParameterxv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(2), 4, "glGetTexParameterxv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetTexParameterfv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, float*)>("glGetTexParameterfv");
        if (function == nullptr) {
            return;
        }
        float* out = reinterpret_cast<float*>(call.Mapped(call.Arg(2), 4 * sizeof(float)));
        if (out == nullptr) {
            RejectBuffer("glGetTexParameterfv", call.Arg(2), 4 * sizeof(float));
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });
    registry.Add("glGetTexParameteriv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetTexParameteriv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), 4 * sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetTexParameteriv", call.Arg(2), 4 * sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });

    // ---- GLES 1.x queries ---------------------------------------------------
    //
    // The ES1 getters and their fixed-point twins are the readback side of the
    // fixed-function state above. A title that seeds its own render state from
    // a query and receives nothing puts the defaults back on every frame.
    registry.Add("glGetFixedv", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int*)>("glGetFixedv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(1), FixedQueryCount(call.Arg(0)), "glGetFixedv");
        if (out != nullptr) {
            function(call.Arg(0), out);
        }
    });
    // Client array pointers are guest addresses that the container translates on
    // the way in, so the value the guest could read back is a host pointer it must
    // never see. Answering null is the only answer that cannot be dereferenced
    // into host memory.
    registry.Add("glGetPointerv", [](HleCall& call) {
        int* out = QueryArg<int>(call, call.Arg(1), 1, "glGetPointerv");
        if (out != nullptr) {
            *out = 0;
        }
    });
    registry.Add("glGetClipPlanef", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, float*)>("glGetClipPlanef");
        if (function == nullptr) {
            return;
        }
        float* out = QueryArg<float>(call, call.Arg(1), 4, "glGetClipPlanef");
        if (out != nullptr) {
            function(call.Arg(0), out);
        }
    });
    registry.Add("glGetClipPlanex", [](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int, int*)>("glGetClipPlanex");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(1), 4, "glGetClipPlanex");
        if (out != nullptr) {
            function(call.Arg(0), out);
        }
    });
    registry.Add("glGetLightfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float*)>("glGetLightfv");
        if (function == nullptr) {
            return;
        }
        float* out = QueryArg<float>(call, call.Arg(2), 4, "glGetLightfv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetLightxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetLightxv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(2), 4, "glGetLightxv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetMaterialfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float*)>("glGetMaterialfv");
        if (function == nullptr) {
            return;
        }
        float* out = QueryArg<float>(call, call.Arg(2), 4, "glGetMaterialfv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetMaterialxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetMaterialxv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(2), 4, "glGetMaterialxv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetTexEnvfv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, float*)>("glGetTexEnvfv");
        if (function == nullptr) {
            return;
        }
        float* out = QueryArg<float>(call, call.Arg(2), 4, "glGetTexEnvfv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetTexEnviv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetTexEnviv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(2), 4, "glGetTexEnviv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGetTexEnvxv", [](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, unsigned int, int*)>("glGetTexEnvxv");
        if (function == nullptr) {
            return;
        }
        int* out = QueryArg<int>(call, call.Arg(2), 4, "glGetTexEnvxv");
        if (out != nullptr) {
            function(call.Arg(0), call.Arg(1), out);
        }
    });
    registry.Add("glGenerateMipmap", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glGenerateMipmap");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glIsTexture", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsTexture");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });

    // ---- framebuffer objects (core in GLES 2.0) ---------------------------

    registry.Add("glGenFramebuffers", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, unsigned int*)>("glGenFramebuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenFramebuffers", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteFramebuffers", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, const unsigned int*)>("glDeleteFramebuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteFramebuffers", call.Arg(1), names, length, count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    registry.Add("glBindFramebuffer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindFramebuffer");
        if (function == nullptr) {
            return;
        }
        // The window may be an offscreen frame the container interposes so the
        // finished picture can be sharpened on its way to the panel. The guest
        // asked for its window and gets it; only the id underneath differs.
        function(call.Arg(0), image::FramebufferFor(call.Arg(1)));
    });
    registry.Add("glFramebufferTexture2D", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int, int)>(
                "glFramebufferTexture2D");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3),
                     static_cast<int>(call.Arg(4)));
        }
    });
    registry.Add("glFramebufferRenderbuffer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>(
                "glFramebufferRenderbuffer");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
        }
    });
    registry.Add("glCheckFramebufferStatus", [](HleCall& call) {
        static const auto function = Gl<unsigned int (*)(unsigned int)>("glCheckFramebufferStatus");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glIsFramebuffer", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsFramebuffer");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glGenRenderbuffers", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, unsigned int*)>("glGenRenderbuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer out = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glGenRenderbuffers", call.Arg(1), out, length, count)) {
            return;
        }
        function(count, static_cast<unsigned int*>(out.bytes));
    });
    registry.Add("glDeleteRenderbuffers", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, const unsigned int*)>("glDeleteRenderbuffers");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(0));
        if (count < 0 || count > 65536) {
            return;
        }
        const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
        const Buffer names = GuestBuffer(call, call.Arg(1), length);
        if (!RequireArray("glDeleteRenderbuffers", call.Arg(1), names, length, count)) {
            return;
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    // ES 3's object factories all share one shape: a count and a guest array of
    // GLuint names the driver fills. The names are the only thing that crosses
    // the boundary, so the handler validates the range and hands the arena
    // pointer over. Without these the shim exports the entry point, the call
    // succeeds, and the engine binds object zero because no name was written.
    {
        const auto add_name_array = [&registry](const char* gen_name, const char* del_name,
                                                 const char* host_gen = nullptr,
                                                 const char* host_del = nullptr) {
            const auto gen = Gl<void (*)(int, unsigned int*)>(host_gen != nullptr ? host_gen
                                                                                   : gen_name);
            const auto del = Gl<void (*)(int, const unsigned int*)>(host_del != nullptr ? host_del
                                                                                         : del_name);
            const std::string gen_id = gen_name;
            const std::string del_id = del_name;
            registry.Add(gen_name, [gen, gen_id](HleCall& call) {
                if (gen == nullptr) {
                    return;
                }
                const int count = static_cast<int>(call.Arg(0));
                if (count < 0 || count > 65536) {
                    return;
                }
                const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
                const Buffer out = GuestBuffer(call, call.Arg(1), length);
                if (!RequireArray(gen_id.c_str(), call.Arg(1), out, length, count)) {
                    return;
                }
                gen(count, static_cast<unsigned int*>(out.bytes));
            });
            registry.Add(del_name, [del, del_id](HleCall& call) {
                if (del == nullptr) {
                    return;
                }
                const int count = static_cast<int>(call.Arg(0));
                if (count < 0 || count > 65536) {
                    return;
                }
                const std::size_t length = static_cast<std::size_t>(count) * sizeof(unsigned int);
                const Buffer names = GuestBuffer(call, call.Arg(1), length);
                if (!RequireArray(del_id.c_str(), call.Arg(1), names, length, count)) {
                    return;
                }
                del(count, static_cast<const unsigned int*>(names.bytes));
            });
        };
        add_name_array("glGenVertexArrays", "glDeleteVertexArrays");
        // OES/EXT aliases are what ES 2 engines call; left stubbed they never
        // write a name and every object collapses onto zero. A GLES 1.x context has
        // these two as well, and there the core names jump to address zero.
        add_name_array("glGenVertexArraysOES", "glDeleteVertexArraysOES");
        add_name_array("glGenSamplers", "glDeleteSamplers");
        add_name_array("glGenQueries", "glDeleteQueries");
        add_name_array("glGenQueriesEXT", "glDeleteQueriesEXT", "glGenQueries", "glDeleteQueries");
        add_name_array("glGenTransformFeedbacks", "glDeleteTransformFeedbacks");
        add_name_array("glGenProgramPipelines", "glDeleteProgramPipelines");
        add_name_array("glGenProgramPipelinesEXT", "glDeleteProgramPipelinesEXT",
                       "glGenProgramPipelines", "glDeleteProgramPipelines");
    }

    // Unity 5 skins on ES 3 with transform feedback: a vertex pass writes the
    // skinned vertices into a buffer that the draws then read. Without the
    // varyings the program captures nothing, glBeginTransformFeedback fails,
    // and every skinned mesh is drawn from a buffer nothing wrote.
    registry.Add("glTransformFeedbackVaryings", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const char* const*, unsigned int)>(
                "glTransformFeedbackVaryings");
        if (function == nullptr) {
            return;
        }
        // A bound for the copy, not a GL limit: every name takes at least one
        // capture component, and drivers offer few (the spec minimum, 64, on Mali).
        const int count = static_cast<int>(call.Arg(1));
        if (count < 0 || count > 1024) {
            return;
        }
        std::vector<std::uint32_t> pointers(static_cast<std::size_t>(count), 0);
        const std::size_t pointer_bytes = pointers.size() * sizeof(std::uint32_t);
        if (count > 0 && !call.CopyIn(call.Arg(2), pointers.data(), pointer_bytes)) {
            RejectBuffer("glTransformFeedbackVaryings", call.Arg(2), pointer_bytes);
            return;
        }
        std::vector<std::string> names(pointers.size());
        std::vector<const char*> strings(pointers.size(), nullptr);
        for (std::size_t i = 0; i < pointers.size(); ++i) {
            // The cap only stops a read through a name that was never terminated.
            if (!call.ReadCString(pointers[i], names[i], 1u << 12)) {
                RejectBuffer("glTransformFeedbackVaryings", pointers[i], 1);
                return;
            }
            strings[i] = names[i].c_str();
        }
        function(call.Arg(0), count, strings.data(), call.Arg(3));
    });
    registry.Add("glGetTransformFeedbackVarying", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, int*, int*, unsigned int*, char*)>(
                "glGetTransformFeedbackVarying");
        if (function == nullptr) {
            return;
        }
        const int size = static_cast<int>(call.Arg(2));
        if (size < 0) {
            return;
        }
        int* length = call.Arg(3) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)))
                                       : nullptr;
        int* elements =
            call.Arg(4) != 0 ? reinterpret_cast<int*>(call.Mapped(call.Arg(4), sizeof(int))) : nullptr;
        unsigned int* type =
            call.Arg(5) != 0
                ? reinterpret_cast<unsigned int*>(call.Mapped(call.Arg(5), sizeof(unsigned int)))
                : nullptr;
        const Buffer name = GuestBuffer(call, call.Arg(6), static_cast<std::size_t>(size));
        if ((call.Arg(3) != 0 && length == nullptr) ||
            (call.Arg(4) != 0 && elements == nullptr) ||
            (call.Arg(5) != 0 && type == nullptr) ||
            !CheckBuffer("glGetTransformFeedbackVarying", call.Arg(6), name,
                         static_cast<std::size_t>(size))) {
            return;
        }
        if (MissingObject(call, call.Arg(0), "glGetTransformFeedbackVarying")) {
            if (length != nullptr) *length = 0;
            if (elements != nullptr) *elements = 0;
            if (type != nullptr) *type = 0;
            if (name.bytes != nullptr && size > 0) static_cast<char*>(name.bytes)[0] = '\0';
            return;
        }
        function(call.Arg(0), call.Arg(1), size, length, elements, type,
                 static_cast<char*>(name.bytes));
    });
    registry.Add("glBindRenderbuffer", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindRenderbuffer");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glRenderbufferStorage", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int, int)>("glRenderbufferStorage");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), static_cast<int>(call.Arg(2)),
                     static_cast<int>(call.Arg(3)));
        }
    });
    registry.Add("glIsRenderbuffer", [](HleCall& call) {
        static const auto function = Gl<unsigned char (*)(unsigned int)>("glIsRenderbuffer");
        call.Return(function != nullptr ? function(call.Arg(0)) : 0);
    });
    registry.Add("glGetFramebufferAttachmentParameteriv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, int*)>(
                "glGetFramebufferAttachmentParameteriv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(3), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetFramebufferAttachmentParameteriv", call.Arg(3), sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), call.Arg(2), out);
    });
    registry.Add("glGetRenderbufferParameteriv", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, int*)>("glGetRenderbufferParameteriv");
        if (function == nullptr) {
            return;
        }
        int* out = reinterpret_cast<int*>(call.Mapped(call.Arg(2), sizeof(int)));
        if (out == nullptr) {
            RejectBuffer("glGetRenderbufferParameteriv", call.Arg(2), sizeof(int));
            return;
        }
        function(call.Arg(0), call.Arg(1), out);
    });

    // ---- readback and synchronisation -------------------------------------

    registry.Add("glReadPixels", [state](HleCall& call) {
        static const auto function =
            Gl<void (*)(int, int, int, int, unsigned int, unsigned int, void*)>("glReadPixels");
        if (function == nullptr) {
            return;
        }
        PixelStore store;
        {
            const std::lock_guard lock(state->mutex);
            store = PackStoreLocked(*state);
        }
        const std::uint32_t pack_buffer =
            BoundPixelBuffer(0x88eb /* GL_PIXEL_PACK_BUFFER */);
        const std::size_t length = ImageSize(call.Arg(2), call.Arg(3), call.Arg(4), call.Arg(5),
                                             store.alignment, store.row_length, store.skip_rows,
                                             store.skip_pixels);
        const std::size_t checked = length != 0 ? length : 1;
        void* pixels = nullptr;
        if (pack_buffer != 0) {
            // A bound pixel-pack buffer turns the argument into an offset; the
            // driver writes into its own memory and no guest range is involved.
            pixels = reinterpret_cast<void*>(static_cast<std::uintptr_t>(call.Arg(6)));
        } else if (call.Arg(6) != 0) {
            // The driver writes the whole image; a range it cannot write end to
            // end has to be refused rather than half-filled.
            pixels = call.Mapped(call.Arg(6), checked);
            if (pixels == nullptr) {
                RejectBuffer("glReadPixels", call.Arg(6), checked);
                return;
            }
        }
        function(static_cast<int>(call.Arg(0)), static_cast<int>(call.Arg(1)),
                 static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)), call.Arg(4),
                 call.Arg(5), pixels);
    });
    registry.Add("glFlush", [](HleCall&) {
        static const auto function = Gl<void (*)(void)>("glFlush");
        if (function != nullptr) function();
    });
    registry.Add("glFinish", [](HleCall&) {
        static const auto function = Gl<void (*)(void)>("glFinish");
        if (function != nullptr) function();
    });
}

}  // namespace armbat
