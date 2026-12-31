#include <sched.h>
#include <unistd.h>
#include <cmath>
#include <chrono>
#include <android/log.h>

#include "rio_round.h"
#include "rio_sheets.h"
#include "rio_umbrella.h"
#include "rio_posts.h"
#include "rio_parts.h"
#include "rio_options.h"
#include "rio_static.h"
#include "rio_walls.h"
#include "rio_order.h"
#include "rio_trees.h"
#include <dynarmic/interface/A32/config.h>
#include "rio_roofs.h"
#include "rio_budget.h"
#include "armbat/log.h"
#include <dlfcn.h>
#include <dirent.h>
#include <sys/stat.h>
#include <cstdio>

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <cctype>
#include <thread>
#include <unordered_set>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include <random>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_modules.h"
#include "armbat/hle.h"
#include "rio_sound.h"
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include "armbat/handles.h"
#include "armbat/image_enhance.h"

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

std::atomic<bool> g_rio_draw_notes{false};
std::atomic<bool> g_rio_compact{true};
bool g_rio_city_now = false;                        // the program in use draws streets and houses (render thread only)
std::atomic<bool> g_rio_ring{true};                 // files/rio_noring: gathered draws go through the driver's copy as before
std::atomic<std::uint32_t> g_rio_pictures{0};       // counted up after every picture
std::atomic<std::uint64_t> g_rio_compact_before{0};
std::atomic<std::uint64_t> g_rio_compact_after{0};
std::atomic<std::uint32_t> g_rio_compact_draws{0};

std::string RioFile(const char* name);
namespace {

// The ES 3.0 entry points are exported by libGLESv3.so; libGLESv2.so carries the
// ES 2.0 set and, depending on the platform build, an incomplete copy of the 3.0
// one. Resolving through the ES 2.0 library alone left every 3.0 call null --
// glTexStorage2D, glBindSampler, glDrawBuffers, glMapBufferRange and the rest --
// and a null entry point is silently dropped by the handlers below. An engine on
// the 3.0 path then draws from textures that never received storage and presents
// a black frame with no error anywhere in the log. Both libraries are asked, the
// 3.0 one first.
void* GlSymbol(const char* name) {
    static void* es3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    static void* es2 = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    if (es3 != nullptr) {
        if (void* symbol = ::dlsym(es3, name)) {
            return symbol;
        }
    }
    if (es2 != nullptr) {
        if (void* symbol = ::dlsym(es2, name)) {
            return symbol;
        }
    }
    // A missing entry point used to be indistinguishable from a call that did
    // nothing, which is how the entire ES 3.0 surface stayed dead without a line
    // in the log. Say it once per name.
    static std::mutex reported_mutex;
    static std::set<std::string> reported;
    {
        const std::lock_guard lock(reported_mutex);
        if (reported.insert(name).second) {
            ARMBAT_LOG_WARN("Armbat", "gles: entry point %s is not on this driver", name);
        }
    }
    return nullptr;
}

template <typename Function>
Function Gl(const char* name) {
    return reinterpret_cast<Function>(GlSymbol(name));
}

// GLES 1.x entry points live in a different host library than the ES2 ones, and
// the fixed-function calls below exist only there. The guest asks EGL for a 1.0
// context, so the driver state those calls touch is the state its draw uses.
void* Gl1Symbol(const char* name) {
    static void* library = dlopen("libGLESv1_CM.so", RTLD_NOW | RTLD_LOCAL);
    if (library != nullptr) {
        if (void* symbol = ::dlsym(library, name)) {
            return symbol;
        }
    }
    // Same reasoning as above: an ES1 entry point the host library does not
    // export silently turns the call into a no-op, and the guest state that call
    // would have set never appears.
    static std::mutex reported_mutex;
    static std::set<std::string> reported;
    {
        const std::lock_guard lock(reported_mutex);
        if (reported.insert(name).second) {
            ARMBAT_LOG_WARN("Armbat", "gles: ES1 entry point %s is not on this driver", name);
        }
    }
    return nullptr;
}

template <typename Function>
Function Gl1(const char* name) {
    return reinterpret_cast<Function>(Gl1Symbol(name));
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

void RejectBuffer(const char* name, std::uint32_t address, std::size_t length) {
    static std::atomic<int> reported{0};
    if (reported.fetch_add(1) < 32) {
        ARMBAT_LOG_WARN("Armbat",
                            "gles: %s got unmapped guest range 0x%08x+%zu", name, address,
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

// One cap for the count, for the guest buffer sizing and for the append below.
// The three used to read different limits, so a driver listing a full table
// could be told "65 formats" while the list it then filled held 64.
constexpr int kMaxCompressedFormats = 64;

// Above this the driver's list is not read at all: the temporary buffer would be
// sized from a number no real driver produces, and a wrong number would have the
// host call write past whatever was allocated.
constexpr int kMaxDriverFormats = 1024;

// A driver error the container caused itself, held until the guest asks. Objects
// of this live in GlesState, one per context, because the host error state is per
// context as well.
struct PendingGlError {
    std::atomic<unsigned int> value{0};
};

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
    const unsigned int error = take_error();
    if (error == 0) {
        return;
    }
    unsigned int expected = 0;
    pending.value.compare_exchange_strong(expected, error);
}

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
    const int raw = DriverCompressedFormatCountRaw(pending);
    if (raw > 0 && raw <= kMaxDriverFormats) {
        for (const int format : DriverCompressedFormats(pending, raw)) {
            if (static_cast<unsigned>(format) == kEtc1Format) {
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

// Per-container GL state. The bindings drive the offset/pointer decision for the
// vertex and index calls, the string cache exists because the driver's strings
// live on the host and the guest needs a stable copy in its own address space.
// Keeping both here means a second container in the same process never sees the
// previous container's cells or bindings.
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
    std::uint32_t array_buffer = 0;
    std::uint32_t element_buffer = 0;
    // A bound pixel buffer turns the pixels argument into an offset, so the two
    // have to be told apart before anything is range-checked.
    std::uint32_t unpack_buffer = 0;  // GL_PIXEL_UNPACK_BUFFER
    std::uint32_t pack_buffer = 0;    // GL_PIXEL_PACK_BUFFER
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
    // Keyed by buffer object.
    std::unordered_map<unsigned int, Mapping> mappings;
    // Every binding the driver reports, by target. The four named fields above
    // are the hot paths; a target the container has no field for still has to be
    // known, because a mapped range is looked up by the buffer bound to its
    // target when the guest unmaps it. Both are written only through
    // SetTrackedBinding, so they cannot disagree.
    std::unordered_map<unsigned int, unsigned int> bindings;
    // Client-side vertex arrays: the driver dereferences these only at the draw
    // that reads them, so the range has to be checked there, not at the call
    // that sets the pointer.
    struct ClientArray {
        bool enabled = false;
        std::uint32_t pointer = 0;
        unsigned int buffer = 0;  // non-zero: the pointer is an offset and the data is safe
        int size = 4;
        unsigned int type = 0x1406;  // GL_FLOAT
        int stride = 0;
        bool normalized = false;
        bool integer = false;
    };
    std::array<ClientArray, 16> attribs{};
    std::uint32_t stale = 0;  // the driver's pointer of these still points into the ring, see SettleArrays
    ClientArray legacy_vertex;
    ClientArray legacy_color;
    ClientArray legacy_normal;
    ClientArray legacy_texcoord;
    // Largest index value an element buffer holds, per index width: a draw with
    // client arrays has no other way to know how far the arrays are read.
    struct IndexMax {
        std::uint32_t bytes = 0;
        std::uint32_t shorts = 0;
        std::uint32_t words = 0;
    };
    std::unordered_map<unsigned int, IndexMax> index_max;
};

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
    std::uint32_t name = 0;
    {
        const std::lock_guard lock(state->mutex);
        name = state->element_buffer;
    }
    if (name == 0) {
        return;
    }
    const GlesState::IndexMax scan = ScanIndexMax(data, length);
    const std::lock_guard lock(state->mutex);
    GlesState::IndexMax& cell = state->index_max[name];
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

bool HasClientArrays(const std::shared_ptr<GlesState>& state) {
    const std::lock_guard lock(state->mutex);
    for (const GlesState::ClientArray& array : state->attribs) {
        if (array.enabled && array.buffer == 0) {
            return true;
        }
    }
    return state->legacy_vertex.enabled || state->legacy_color.enabled ||
           state->legacy_normal.enabled || state->legacy_texcoord.enabled;
}

// The driver dereferences a client-side array only when the draw runs, so the
// check belongs here, with the largest vertex index the draw can reach. Only
// arrays without a buffer object need it: with a buffer bound the driver reads
// its own memory.
bool ValidateDrawArrays(HleCall& call, const std::shared_ptr<GlesState>& state,
                        const char* name, std::uint64_t max_index, bool bounded) {
    if (!bounded) {
        return true;
    }
    const auto check = [&](const GlesState::ClientArray& array) {
        if (!array.enabled || array.buffer != 0 || array.size <= 0) {
            return true;
        }
        const std::size_t element = AttributeElementSize(array.type);
        if (element == 0) {
            return true;
        }
        const std::uint64_t stride =
            array.stride > 0 ? static_cast<std::uint64_t>(array.stride)
                             : static_cast<std::uint64_t>(array.size) * element;
        const std::uint64_t end = static_cast<std::uint64_t>(array.pointer) +
                                  max_index * stride +
                                  static_cast<std::uint64_t>(array.size) * element;
        if (end > 0xffffffffull) {
            RejectBuffer(name, array.pointer, 1);
            return false;
        }
        const std::size_t length = static_cast<std::size_t>(end - array.pointer);
        if (call.Mapped(array.pointer, length) == nullptr) {
            RejectBuffer(name, array.pointer, length);
            return false;
        }
        return true;
    };
    const std::lock_guard lock(state->mutex);
    for (const GlesState::ClientArray& array : state->attribs) {
        if (!check(array)) {
            return false;
        }
    }
    return check(state->legacy_vertex) && check(state->legacy_color) &&
           check(state->legacy_normal) && check(state->legacy_texcoord);
}

// The parts of a picture, timed (tools/clock, a library for measuring only): in and out come from the game, what lies inside a part is taken off it.
class RioParts2 {
public:
    static constexpr int kGl = 61, kGather = 62;
    void In(int id) {
        if (id == 0 && depth_ == 0) Frame();
        if (depth_ >= 60) return;
        way_[depth_++] = {id, Now(), 0};
    }
    void Out(int id) {
        while (depth_ > 0) {
            const Part p = way_[--depth_];
            const long long all = Now() - p.at;
            all_[p.id] += all; own_[p.id] += all - p.inside; ++times_[p.id];
            if (depth_ > 0) way_[depth_ - 1].inside += all;
            if (p.id == id) break;
        }
    }
    bool on = false;

private:
    struct Part { int id; long long at, inside; };
    static long long Now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
    void Frame() {
        const long long now = Now();
        if (since_ == 0) since_ = now;
        if (++frames_ < 60 || now - since_ < 8000000000ll) return;
        static const char* const kNames[] = {"picture draw", "update", "world update", "menus update", "flash advance", "flash display", "hud update", "minimap draw", "3d draw", "2d draw", "scene draw", "culling", "render lists", "city piece", "mesh node", "scene update", "custom scene update", "positions", "animate root", "skin", "skin box", "person", "player", "npc", "car", "vehicle", "vehicle step", "car step", "ai", "box2d", "physics boxes", "static collisions", "physics height", "test ray", "cover", "person node", "motion", "anim of person", "spawn", "spawn zones", "garbage", "scripts", "sound", "texture stream", "city stream", "streaming update", "camera", "trains", "present", "blur", "post", "checkpoint", "scene nodes", "despawn check", "menus draw", "sun", "daytime"};
        std::vector<int> order;
        for (int i = 0; i < 64; ++i) if (times_[i] > 0) order.push_back(i);
        std::sort(order.begin(), order.end(), [this](int a, int b) { return own_[a] > own_[b]; });
        ARMBAT_LOG_INFO("RioClock2", "pictures %d in %.1f s", frames_, (now - since_) / 1e9);
        for (int i : order) {
            const char* name = i == kGl ? "gl draws" : i == kGather ? "gather" : i < static_cast<int>(std::size(kNames)) ? kNames[i] : "?";
            ARMBAT_LOG_INFO("RioClock2", "own %6.3f all %6.3f times %6.1f %s", own_[i] / 1e6 / frames_, all_[i] / 1e6 / frames_, static_cast<double>(times_[i]) / frames_, name);
        }
        std::fill(std::begin(own_), std::end(own_), 0); std::fill(std::begin(all_), std::end(all_), 0); std::fill(std::begin(times_), std::end(times_), 0);
        frames_ = 0; since_ = now;
    }
    Part way_[60] = {};
    int depth_ = 0, frames_ = 0;
    long long own_[64] = {}, all_[64] = {}, times_[64] = {}, since_ = 0;
};
RioParts2 rio_clock2;
struct RioClockScope {
    explicit RioClockScope(int id) : id_(rio_clock2.on ? id : -1) { if (id_ >= 0) rio_clock2.In(id_); }
    ~RioClockScope() { if (id_ >= 0) rio_clock2.Out(id_); }
    int id_;
};

// Revival: the city is drawn from one large client-side vertex pool, and the driver copies the whole index range of every
// draw (up to 500 KB for a few hundred indices, 40-100 MB a frame). This gathers the vertices a draw really uses into a
// small array, renumbers the indices and draws from that. Returns false when the draw does not qualify.
template <std::size_t Words>
void GatherFixed(std::byte* out, const std::byte* base, std::size_t stride, const std::uint16_t* used, std::uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i) {
        std::memcpy(out + i * Words * 4, base + used[i] * stride, Words * 4);
    }
}

// The gathered vertices go straight into memory the graphics chip reads (GL_EXT_buffer_storage), so the driver has nothing
// left to copy. Four parts used in turn; a part is written again only after the fence behind its last draw has passed.
class DrawRing {
public:
    static constexpr std::size_t kPart = std::size_t{6} << 20;
    static constexpr unsigned kParts = 4;

    // Room for bytes, or null: then the driver copies as before.
    std::byte* Take(std::size_t bytes, std::size_t* at) {
        const std::uint32_t picture = g_rio_pictures.load(std::memory_order_relaxed);
        if (picture != picture_) {
            picture_ = picture;
            if (!Alive()) Make();
        }
        if (map_ == nullptr || bytes > kPart) return nullptr;
        if (used_ + bytes > kPart) {
            fences_[part_] = fence_(0x9117, 0);  // GL_SYNC_GPU_COMMANDS_COMPLETE
            part_ = (part_ + 1) % kParts;
            used_ = 0;
            if (fences_[part_] != nullptr) {
                const unsigned how = wait_(fences_[part_], 1, 1000000000ull);
                forget_(fences_[part_]);
                fences_[part_] = nullptr;
                if (how == 0x911B || how == 0x911D) {  // over a second, or failed: not worth the risk
                    ARMBAT_LOG_WARN("RioRing", "wait ended with 0x%x, ring off", how);
                    map_ = nullptr;
                    refused_ = true;
                    return nullptr;
                }
            }
        }
        *at = part_ * kPart + used_;
        used_ = (used_ + bytes + 63) & ~std::size_t{63};
        return map_ + *at;
    }
    unsigned Name() const { return name_; }

private:
    bool Alive() {
        if (refused_) return true;
        if (map_ == nullptr || CurrentEglContext() != context_) return false;
        int bound = 0;
        void* map = nullptr;
        get_(0x8894, &bound);
        bind_(0x8892, name_);
        pointer_(0x8892, 0x88BD, &map);
        bind_(0x8892, static_cast<unsigned>(bound));
        if (map != map_) {
            while (error_() != 0) {}
            return false;
        }
        return true;
    }
    void Make() {
        map_ = nullptr;
        name_ = 0;
        used_ = 0;
        part_ = 0;
        fences_.fill(nullptr);  // a lost context took them along
        context_ = CurrentEglContext();
        const auto text = Gl<const unsigned char* (*)(unsigned)>("glGetString");
        const char* const list = text != nullptr ? reinterpret_cast<const char*>(text(0x1F03)) : nullptr;
        const auto storage = Gl<void (*)(unsigned, std::intptr_t, const void*, unsigned)>("glBufferStorageEXT");
        const auto range = Gl<void* (*)(unsigned, std::intptr_t, std::intptr_t, unsigned)>("glMapBufferRange");
        const auto names = Gl<void (*)(int, unsigned*)>("glGenBuffers");
        get_ = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
        bind_ = Gl<void (*)(unsigned, unsigned)>("glBindBuffer");
        pointer_ = Gl<void (*)(unsigned, unsigned, void**)>("glGetBufferPointerv");
        fence_ = Gl<void* (*)(unsigned, unsigned)>("glFenceSync");
        wait_ = Gl<unsigned (*)(void*, unsigned, std::uint64_t)>("glClientWaitSync");
        forget_ = Gl<void (*)(void*)>("glDeleteSync");
        error_ = Gl<unsigned (*)()>("glGetError");
        if (list == nullptr || std::strstr(list, "GL_EXT_buffer_storage") == nullptr || storage == nullptr || range == nullptr || names == nullptr || get_ == nullptr ||
            bind_ == nullptr || pointer_ == nullptr || fence_ == nullptr || wait_ == nullptr || forget_ == nullptr || error_ == nullptr) {
            refused_ = true;
            ARMBAT_LOG_INFO("RioRing", "not available here");
            return;
        }
        int bound = 0;
        get_(0x8894, &bound);
        names(1, &name_);
        bind_(0x8892, name_);
        constexpr unsigned kHow = 0x2 | 0x40 | 0x80;  // write, persistent, coherent
        storage(0x8892, kPart * kParts, nullptr, kHow);
        map_ = static_cast<std::byte*>(range(0x8892, 0, kPart * kParts, kHow));
        bind_(0x8892, static_cast<unsigned>(bound));
        if (map_ == nullptr) {
            refused_ = true;
            while (error_() != 0) {}
        }
        ARMBAT_LOG_INFO("RioRing", "ring of %zu MB %s", kPart * kParts >> 20, map_ != nullptr ? "ready" : "refused");
    }

    std::byte* map_ = nullptr;
    void* context_ = nullptr;
    unsigned name_ = 0, part_ = 0;
    std::size_t used_ = 0;
    std::uint32_t picture_ = 0xffffffff;
    bool refused_ = false;
    std::array<void*, kParts> fences_{};
    void (*get_)(unsigned, int*) = nullptr;
    void (*bind_)(unsigned, unsigned) = nullptr;
    void (*pointer_)(unsigned, unsigned, void**) = nullptr;
    void* (*fence_)(unsigned, unsigned) = nullptr;
    unsigned (*wait_)(void*, unsigned, std::uint64_t) = nullptr;
    void (*forget_)(void*) = nullptr;
    unsigned (*error_)() = nullptr;
};

// The buffer the city's corners stay in (rio_static.h). On the night of 30 Dec it drew plates over the screen, because only two corners of a piece were looked at; now all of them,
// every time (0.14 ms for 1.8 MB). files/rio_static 0 = off.
bool rio_static_on = true;
// Which cores the game's thread may use. files/rio_big: 0 or no file = all of them, the system chooses; 1 = only the fastest kind; 2 = all but the fastest kind. On the owner's tablet the system
// keeps the thread on the six middle cores while the two fastest are idle (30 Dec). To measure with; called on the game's own thread, every two seconds.
void RioCores() {
    static int now = 0;
    int want = 0;
    if (std::FILE* f = std::fopen(RioFile("rio_big").c_str(), "r")) { if (std::fscanf(f, "%d", &want) != 1) want = 0; std::fclose(f); }
    if (want == now) return;
    now = want;
    long top = 0, speed[64] = {};
    const int count = std::min<int>(64, static_cast<int>(::sysconf(_SC_NPROCESSORS_CONF)));
    for (int i = 0; i < count; ++i) {
        char name[96]; std::snprintf(name, sizeof(name), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        if (std::FILE* f = std::fopen(name, "r")) { if (std::fscanf(f, "%ld", &speed[i]) != 1) speed[i] = 0; std::fclose(f); }
        top = std::max(top, speed[i]);
    }
    cpu_set_t set; CPU_ZERO(&set); int used = 0;
    for (int i = 0; i < count; ++i) if (want == 0 || top == 0 || (want == 1) == (speed[i] == top)) { CPU_SET(i, &set); ++used; }
    const int result = used == 0 ? -1 : ::sched_setaffinity(0, sizeof(set), &set);
    ARMBAT_LOG_INFO("RioCores", "mode %d: %d of %d cores, fastest %ld kHz, answer %d, now on core %d", want, used, count, top, result, ::sched_getcpu());
}
std::atomic<int> rio_second_mode{0};                             // files/rio_second: 0 = one core, 1 = a helper looks at the city's corners ahead, 2 = on trial (rio_second.h)
thread_local rio_static::Helper* rio_second = nullptr;
class CityBuffer {
public:
    static constexpr std::size_t kSize = std::size_t{96} << 20;
    rio_static::Store store;
    bool Ready() {
        const std::uint32_t picture = g_rio_pictures.load(std::memory_order_relaxed);
        if (picture != picture_) {
            picture_ = picture;
            if (!refused_ && !Alive()) Make();
            store.helper.mode = rio_second_mode.load(std::memory_order_relaxed); rio_second = &store.helper;
            if (picture % 600 == 0 && store.Ready()) {
                ARMBAT_LOG_INFO("RioStatic", "600 pictures: %llu draws from the buffer, %llu as before, %llu KB written", static_cast<unsigned long long>(store.used), static_cast<unsigned long long>(store.refused), static_cast<unsigned long long>(store.written >> 10));
                store.used = store.refused = store.written = 0;
                rio_static::Helper& h = store.helper;
                if (h.mode != 0) ARMBAT_LOG_INFO("RioSecond", "600 pictures, mode %d: %llu pieces known from the second core or from before, %llu looked at here, %llu wrong", h.mode, static_cast<unsigned long long>(h.saved), static_cast<unsigned long long>(h.looked), static_cast<unsigned long long>(h.wrong));
                h.saved = h.looked = h.wrong = 0;
            }
        }
        return store.Ready();
    }
    unsigned Name() const { return name_; }

private:
    bool Alive() {
        if (map_ == nullptr || CurrentEglContext() != context_) return false;
        int bound = 0;
        void* map = nullptr;
        get_(0x8894, &bound);
        bind_(0x8892, name_);
        pointer_(0x8892, 0x88BD, &map);
        bind_(0x8892, static_cast<unsigned>(bound));
        if (map == map_) return true;
        while (error_() != 0) {}
        return false;
    }
    void Make() {
        map_ = nullptr; name_ = 0; store.Reset(nullptr, 0);
        context_ = CurrentEglContext();
        const auto text = Gl<const unsigned char* (*)(unsigned)>("glGetString");
        const char* const list = text != nullptr ? reinterpret_cast<const char*>(text(0x1F03)) : nullptr;
        const auto storage = Gl<void (*)(unsigned, std::intptr_t, const void*, unsigned)>("glBufferStorageEXT");
        const auto range = Gl<void* (*)(unsigned, std::intptr_t, std::intptr_t, unsigned)>("glMapBufferRange");
        const auto names = Gl<void (*)(int, unsigned*)>("glGenBuffers");
        get_ = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
        bind_ = Gl<void (*)(unsigned, unsigned)>("glBindBuffer");
        pointer_ = Gl<void (*)(unsigned, unsigned, void**)>("glGetBufferPointerv");
        error_ = Gl<unsigned (*)()>("glGetError");
        const long pages = ::sysconf(_SC_PHYS_PAGES), page = ::sysconf(_SC_PAGE_SIZE);
        const bool small = pages > 0 && page > 0 && static_cast<double>(pages) * static_cast<double>(page) < 3.4e9;          // a phone with 3 GB has no 96 MB to give away
        if (small || list == nullptr || std::strstr(list, "GL_EXT_buffer_storage") == nullptr || storage == nullptr || range == nullptr || names == nullptr || get_ == nullptr || bind_ == nullptr || pointer_ == nullptr || error_ == nullptr) {
            refused_ = true;
            ARMBAT_LOG_INFO("RioStatic", "not available here");
            return;
        }
        int bound = 0;
        get_(0x8894, &bound);
        while (error_() != 0) {}
        names(1, &name_);
        bind_(0x8892, name_);
        constexpr unsigned kHow = 0x2 | 0x40 | 0x80;  // write, persistent, coherent
        storage(0x8892, kSize, nullptr, kHow);
        map_ = static_cast<std::byte*>(range(0x8892, 0, kSize, kHow));
        bind_(0x8892, static_cast<unsigned>(bound));
        if (map_ == nullptr) { refused_ = true; while (error_() != 0) {} }
        store.Reset(map_, map_ != nullptr ? kSize : 0);
        ARMBAT_LOG_INFO("RioStatic", "room of %zu MB %s", kSize >> 20, map_ != nullptr ? "ready" : "refused");
    }
    std::byte* map_ = nullptr;
    void* context_ = nullptr;
    unsigned name_ = 0;
    std::uint32_t picture_ = 0xffffffff;
    bool refused_ = false;
    void (*get_)(unsigned, int*) = nullptr;
    void (*bind_)(unsigned, unsigned) = nullptr;
    void (*pointer_)(unsigned, unsigned, void**) = nullptr;
    unsigned (*error_)() = nullptr;
};
DrawRing& Ring() { thread_local DrawRing ring; return ring; }

// Before a draw that reads the guest's own arrays: the pointers a gathered draw left in the ring go back.
void SettleArrays(HleCall& call, const std::shared_ptr<GlesState>& state) {
    const std::lock_guard lock(state->mutex);
    if (state->stale == 0) {
        return;
    }
    static const auto attrib_pointer =
        Gl<void (*)(unsigned int, int, unsigned int, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    if (state->array_buffer != 0) {
        bind(0x8892, 0);
    }
    for (unsigned int i = 0; i < state->attribs.size(); ++i) {
        if ((state->stale >> i & 1) != 0) {
            const GlesState::ClientArray& a = state->attribs[i];
            attrib_pointer(i, a.size, a.type, a.normalized ? 1 : 0, a.stride, call.Mapped(a.pointer, 1));
        }
    }
    state->stale = 0;
    if (state->array_buffer != 0) {
        bind(0x8892, state->array_buffer);
    }
}

}  // namespace
std::string RioClockPath();
std::string RioFile(const char* name);
namespace {

// Rounder vehicles (rio_round.h). The first time a vehicle's part is drawn its corners and triangles are read, smoothed and kept in buffers of our own; from then on the part is drawn from
// those. A dent changes the corners the game hands over: then it is made again. files/rio_models: 0 = the models of 2011.
thread_local std::array<int, 32> rio_unit_sheet = [] { std::array<int, 32> a; a.fill(-1); return a; }();      // which of the cars' pictures (rio_cars.bin) is bound to each unit, -1 = none
float rio_eye[3] = {0, 0, 0};                                     // the camera, from the game
namespace rio_vehicles {
std::unordered_map<unsigned int, unsigned int> versions;   // how often the game wrote into a buffer
void Touched(const std::shared_ptr<GlesState>& state, unsigned int target) {
    const std::lock_guard lock(state->mutex);
    const unsigned int name = target == 0x8893 ? state->element_buffer : target == 0x8892 ? state->array_buffer : 0;
    if (name != 0) ++versions[name];
}
// Real wheels, made out of the game's own pictures (tools/wheels_gen.py): files/rio_wheels.bin = "RIOW", how many, then for each the key of the wheel it replaces, corners, numbers.
struct Wheels {
    std::vector<char> data;
    struct One { std::uint32_t corners, index, at; };
    std::unordered_map<std::uint64_t, One> all;
    Wheels() {
        std::FILE* const f = std::fopen(RioFile("rio_wheels.bin").c_str(), "rb");
        if (f == nullptr) return;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 8 && size < 64l << 20) { data.resize(static_cast<std::size_t>(size)); if (std::fread(data.data(), 1, data.size(), f) != data.size()) data.clear(); }
        std::fclose(f);
        if (data.empty() || std::memcmp(data.data(), "RIOW", 4) != 0) { data.clear(); return; }
        std::uint32_t n = 0;
        std::memcpy(&n, data.data() + 4, 4);
        for (std::size_t i = 0, at = 8; i < n && at + 24 <= data.size(); ++i, at += 24) {
            std::uint64_t key; One one; std::uint32_t head[4];
            std::memcpy(&key, data.data() + at, 8); std::memcpy(head, data.data() + at + 8, 16);
            one = {head[0], head[1], head[2]};
            if (one.corners < 65000 && one.at + static_cast<std::uint64_t>(one.corners) * 32 + static_cast<std::uint64_t>(one.index) * 2 <= data.size()) all[key] = one;
        }
        ARMBAT_LOG_INFO("RioModel", "%zu wheels", all.size());
    }
    static std::uint64_t Key(const std::vector<rio_round::Corner>& c) {
        std::uint64_t h = 0xcbf29ce484222325ull;
        const auto add = [&h](float v, float times) { h = (h ^ static_cast<std::uint32_t>(static_cast<std::int32_t>(std::floor(v * times + 0.5f)))) * 0x100000001b3ull; };
        for (const auto& q : c) { add(q.p.x, 4); add(q.p.y, 4); add(q.p.z, 4); add(q.u, 1024); add(q.v, 1024); }
        return h;
    }
    bool Take(std::vector<rio_round::Corner>& c, std::vector<std::uint16_t>& index) const {
        const auto i = all.find(Key(c));
        if (i == all.end()) return false;
        c.resize(i->second.corners); index.resize(i->second.index);
        std::memcpy(c.data(), data.data() + i->second.at, c.size() * 32);
        std::memcpy(index.data(), data.data() + i->second.at + c.size() * 32, index.size() * 2);
        return true;
    }
};
// Lamps, grilles and intakes as real parts (rio_parts.h, tools/car_parts.py). files/rio_parts: 0 = off.
const rio_parts::Set& Parts() {
    static const rio_parts::Set set = [] { rio_parts::Set s; s.Read(RioFile("rio_parts.bin").c_str()); ARMBAT_LOG_INFO("RioModel", "%zu lamps and grilles", s.all.size()); return s; }();
    return set;
}
int parts_on = 1;
struct Model {                 // what a mesh looks like with four times the triangles: worked out once
    bool good = false;
    rio_round::Plan plan;                    // for meshes that the game moves in its own memory: done again whenever they changed
    std::vector<rio_round::Corner> corners;  // room to read into
    unsigned int index = 0;
    int count = 0;
    std::uint32_t used = 0;
    rio_parts::Plan parts;                   // the same with its lamps and grilles, for cars close by that the game moves in its own memory
    unsigned int parts_index = 0;
};
struct Shape { unsigned int array = 0, corners = 0; int count = 0; std::uint64_t state = 0, model = 0; std::uint32_t used = 0; };
struct Paint { int car = -1, place = -1, normal = -1, picture = -1, unit = 0; };
std::unordered_map<std::uint64_t, Shape> shapes;
std::unordered_map<std::uint64_t, Model> models;
std::unordered_map<unsigned int, Paint> paints;
void* context = nullptr;
thread_local unsigned int program = 0;
int level = 1;

std::uint64_t Mix(std::uint64_t h, const void* data, std::size_t size) {
    const auto* p = static_cast<const std::byte*>(data);
    for (; size >= 8; size -= 8, p += 8) { std::uint64_t v; std::memcpy(&v, p, 8); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    if (size >= 4) { std::uint32_t v; std::memcpy(&v, p, 4); h = (h ^ v) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    return h;
}

bool Draw(HleCall& call, const std::shared_ptr<GlesState>& state, unsigned int mode, int count, unsigned int type, std::uint32_t where) {
    if (mode != 4 || type != 0x1403 || count < 24 || count > 12000 || count % 3 != 0 || program == 0) return false;
    using Clock = std::chrono::steady_clock;
    static auto checked = Clock::now() - std::chrono::seconds(9);
    static std::uint32_t tick = 0;
    static int fresh = 0;            // shapes made since the last look at the clock: a few at a time, or a full street would stutter
    static auto spent = Clock::now();
    const auto now = Clock::now();
    if (now - checked > std::chrono::seconds(2)) {
        checked = now;
        std::string path = RioClockPath();
        path.replace(path.rfind('/') + 1, std::string::npos, "rio_models");
        level = 1;
        if (std::FILE* f = std::fopen(path.c_str(), "r")) { if (std::fscanf(f, "%d", &level) != 1) level = 1; std::fclose(f); }
        parts_on = 1;
        if (std::FILE* f = std::fopen(RioFile("rio_parts").c_str(), "r")) { if (std::fscanf(f, "%d", &parts_on) != 1) parts_on = 1; std::fclose(f); }
    }
    if (level == 0) return false;
    if (void* const here = CurrentEglContext(); here != context) { context = here; shapes.clear(); models.clear(); paints.clear(); }
    static const auto uniform = Gl<int (*)(unsigned int, const char*)>("glGetUniformLocation");
    static const auto attrib = Gl<int (*)(unsigned int, const char*)>("glGetAttribLocation");
    static const auto draw = Gl<void (*)(unsigned int, int, unsigned int, const void*)>("glDrawElements");
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    static const auto map = Gl<void* (*)(unsigned int, std::ptrdiff_t, std::ptrdiff_t, unsigned int)>("glMapBufferRange");
    static const auto unmap = Gl<unsigned char (*)(unsigned int)>("glUnmapBuffer");
    static const auto names = Gl<void (*)(int, unsigned int*)>("glGenBuffers");
    static const auto forget = Gl<void (*)(int, const unsigned int*)>("glDeleteBuffers");
    static const auto fill = Gl<void (*)(unsigned int, std::ptrdiff_t, const void*, unsigned int)>("glBufferData");
    static const auto arrays = Gl<void (*)(int, unsigned int*)>("glGenVertexArrays");
    static const auto unarray = Gl<void (*)(int, const unsigned int*)>("glDeleteVertexArrays");
    static const auto array = Gl<void (*)(unsigned int)>("glBindVertexArray");
    static const auto pointer = Gl<void (*)(unsigned int, int, unsigned int, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto enable = Gl<void (*)(unsigned int)>("glEnableVertexAttribArray");
    if (!uniform || !attrib || !draw || !bind || !map || !unmap || !names || !forget || !fill || !arrays || !unarray || !array || !pointer || !enable) return false;
    auto known = paints.find(program);
    if (known == paints.end()) {
        Paint p;
        p.car = uniform(program, "CarSpecLUTSampler");
        if (p.car >= 0) { p.place = attrib(program, "Vertex"); p.normal = attrib(program, "Normal"); p.picture = attrib(program, "TexCoord0");
            static const auto value = Gl<void (*)(unsigned int, int, int*)>("glGetUniformiv"); if (const int at = uniform(program, "DiffuseSampler"); at >= 0 && value != nullptr) value(program, at, &p.unit); if (p.unit < 0 || p.unit > 31) p.unit = 0; }
        known = paints.emplace(program, p).first;
    }
    const Paint paint = known->second;
    if (paint.car < 0 || paint.place < 0 || paint.normal < 0 || paint.picture < 0 || paint.place > 15 || paint.normal > 15 || paint.picture > 15) return false;

    GlesState::ClientArray parts[3];
    unsigned int element = 0, bound = 0, written[4] = {0, 0, 0, 0};
    {
        const std::lock_guard lock(state->mutex);
        parts[0] = state->attribs[paint.place]; parts[1] = state->attribs[paint.normal]; parts[2] = state->attribs[paint.picture];
        element = state->element_buffer; bound = state->array_buffer;
        for (int i = 0; i < 3; ++i) if (parts[i].buffer != 0) written[i] = versions[parts[i].buffer];
        if (element != 0) written[3] = versions[element];
    }
    constexpr int kSize[3] = {3, 3, 2};
    for (int i = 0; i < 3; ++i) {
        if (!parts[i].enabled || parts[i].type != 0x1406 || parts[i].size < kSize[i]) return false;
        if (parts[i].stride == 0) parts[i].stride = parts[i].size * 4;
    }
    // Which model: the triangles, and for buffers their names and how often they were written. Where: the place of the corners. State: for the game's own memory a sample of what stands there.
    const bool moving = parts[0].buffer == 0;
    if (moving && count < 900) return false;                 // the plain model for further away
    std::uint64_t model_key = 0x52494f;
    const int sheet = parts_on != 0 ? rio_unit_sheet[static_cast<std::size_t>(paint.unit)] : -1;
    if (sheet >= 0) model_key = Mix(model_key, &sheet, 4);
    const std::uint32_t head[] = {static_cast<std::uint32_t>(count), where, element, written[3], static_cast<std::uint32_t>(paint.place | paint.normal << 8 | paint.picture << 16), moving ? 1u : 0u};
    model_key = Mix(model_key, head, sizeof head);
    const std::uint16_t* index = nullptr;
    if (element == 0) {
        if ((where & 1) != 0) return false;
        index = reinterpret_cast<const std::uint16_t*>(call.Mapped(where, static_cast<std::size_t>(count) * 2));
        if (index == nullptr) return false;
        for (int i = 0; i < count; i += 37) model_key = Mix(model_key ^ index[i], &i, 4);
    }
    std::uint64_t key = model_key;
    for (int i = 0; i < 3; ++i) {
        const std::uint32_t one[] = {parts[i].pointer, parts[i].buffer, written[i], static_cast<std::uint32_t>(parts[i].stride)};
        key = Mix(key, one, sizeof one);
        if (parts[i].buffer != 0) model_key = Mix(model_key, one, sizeof one);
    }
    ++tick;
    constexpr int kAt[3] = {0, 12, 24};
    const auto read = [&](std::vector<rio_round::Corner>& to, bool all) {         // all = also what lies in buffers, which makes the driver wait: once for a model
        const std::size_t n = to.size();
        for (int i = 0; i < 3; ++i) {
            if (parts[i].buffer != 0 && !all) continue;
            const std::size_t length = (n - 1) * static_cast<std::size_t>(parts[i].stride) + kSize[i] * 4;
            const std::byte* data = nullptr;
            if (parts[i].buffer != 0) { bind(0x8892, parts[i].buffer); data = static_cast<const std::byte*>(map(0x8892, parts[i].pointer, static_cast<std::ptrdiff_t>(length), 1)); }
            else data = reinterpret_cast<const std::byte*>(call.Mapped(parts[i].pointer, length));
            if (data == nullptr) return false;
            auto* out = reinterpret_cast<std::byte*>(to.data()) + kAt[i];
            const std::size_t size = static_cast<std::size_t>(kSize[i]) * 4, step = static_cast<std::size_t>(parts[i].stride);
            if (size == 12) for (std::size_t k = 0; k < n; ++k) std::memcpy(out + k * 32, data + k * step, 12);
            else for (std::size_t k = 0; k < n; ++k) std::memcpy(out + k * 32, data + k * step, 8);
            if (parts[i].buffer != 0) unmap(0x8892);
        }
        return true;
    };
    auto known_model = models.find(model_key);
    static std::vector<rio_round::Corner> ready;
    if (known_model == models.end()) {
        if (now - spent > std::chrono::milliseconds(8)) { spent = now; fresh = 0; }
        if (fresh >= 2) return false;                        // this picture still the plain one
        ++fresh;
        if (models.size() >= 500) {
            auto old = std::min_element(models.begin(), models.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
            for (auto i = shapes.begin(); i != shapes.end();) {
                if (i->second.model != old->first) { ++i; continue; }
                unarray(1, &i->second.array); forget(1, &i->second.corners); i = shapes.erase(i);
            }
            if (old->second.index != 0) forget(1, &old->second.index);
            if (old->second.parts_index != 0) forget(1, &old->second.parts_index);
            models.erase(old);
        }
        Model model;
        std::vector<std::uint16_t> list;
        if (index != nullptr) list.assign(index, index + count);
        else if (const void* const p = map(0x8893, static_cast<std::ptrdiff_t>(where), static_cast<std::ptrdiff_t>(count) * 2, 1); p != nullptr) {
            list.resize(static_cast<std::size_t>(count));
            std::memcpy(list.data(), p, list.size() * 2);
            unmap(0x8893);
        }
        const int before = count / 3;
        bool taken = false;
        if (!list.empty()) {
            model.corners.resize(static_cast<std::size_t>(*std::max_element(list.begin(), list.end())) + 1);
            model.good = model.corners.size() >= 3 && read(model.corners, true);
            if (moving) model.good = model.good && rio_round::Make(model.corners.data(), static_cast<int>(model.corners.size()), list.data(), before, model.plan);
            else if (static const Wheels wheels; model.good && before <= 400 && wheels.Take(model.corners, list)) taken = true;
            else for (int round = before <= 200 ? 2 : 1; model.good && round > 0; --round) {
                for (auto& c : model.corners) c.n = rio_round::Unit(c.n);
                model.good = rio_round::Make(model.corners.data(), static_cast<int>(model.corners.size()), list.data(), static_cast<int>(list.size()) / 3, model.plan);
                if (!model.good) break;
                std::vector<rio_round::Corner> out(static_cast<std::size_t>(model.plan.out()));
                rio_round::Apply(model.plan, model.corners.data(), out.data());
                model.corners = std::move(out);
                list = std::move(model.plan.index);
            }
            bool lamps = false;
            if (model.good && sheet >= 0 && !taken && before >= 250) {
                if (moving) {
                    std::vector<rio_round::Corner> out(static_cast<std::size_t>(model.plan.out()));
                    rio_round::Apply(model.plan, model.corners.data(), out.data());
                    lamps = rio_parts::Make(out.data(), model.plan.out(), model.plan.index.data(), static_cast<int>(model.plan.index.size()) / 3, Parts(), sheet, model.parts);
                    if (!lamps) model.parts = {};
                } else {
                    rio_parts::Plan parts;
                    lamps = rio_parts::Make(model.corners.data(), static_cast<int>(model.corners.size()), list.data(), static_cast<int>(list.size()) / 3, Parts(), sheet, parts);
                    if (lamps) { model.corners.resize(static_cast<std::size_t>(parts.out())); rio_parts::Apply(parts, model.corners.data()); list = std::move(parts.index); }
                }
            }
            if (lamps && moving) {
                names(1, &model.parts_index);
                bind(0x8893, model.parts_index);
                fill(0x8893, static_cast<std::ptrdiff_t>(model.parts.index.size() * 2), model.parts.index.data(), 0x88E4);
                bind(0x8893, element);
            }
            if (model.good) {
                const std::vector<std::uint16_t>& all = moving ? model.plan.index : list;
                model.count = static_cast<int>(all.size());
                names(1, &model.index);
                bind(0x8893, model.index);
                fill(0x8893, static_cast<std::ptrdiff_t>(all.size() * 2), all.data(), 0x88E4);
                bind(0x8893, element);
            }
            static int said = 0;
            if (said < 80) {
                ++said;
                ARMBAT_LOG_INFO("RioModel", "%d triangles -> %d, from %s, %.2f ms%s%s", before, model.count / 3, moving ? "memory" : "a buffer",
                                std::chrono::duration<double, std::milli>(Clock::now() - now).count(), model.good ? "" : ", left as it is", taken ? ", real wheel" : lamps ? ", lamps and grilles" : "");
            }
        }
        bind(0x8892, bound);
        known_model = models.emplace(model_key, std::move(model)).first;
    }
    Model& model = known_model->second;
    model.used = tick;
    if (!model.good) return false;
    std::uint64_t state_now = 1;
    if (moving) {
        for (int i = 0; i < 3; ++i) {
            if (parts[i].buffer != 0) continue;
            const std::size_t n = model.corners.size();
            const auto* const data = reinterpret_cast<const std::byte*>(call.Mapped(parts[i].pointer, (n - 1) * static_cast<std::size_t>(parts[i].stride) + kSize[i] * 4));
            if (data == nullptr) return false;
            for (std::size_t k = 0; k < n; k += 9) state_now = Mix(state_now, data + k * static_cast<std::size_t>(parts[i].stride), static_cast<std::size_t>(kSize[i]) * 4);
        }
    }
    bool fine = false;                                       // close enough for its lamps and grilles: 25 m
    if (model.parts_index != 0) {
        const auto* const at = reinterpret_cast<const std::byte*>(call.Mapped(parts[0].pointer, 12));
        float p[3] = {0, 0, 0};
        if (at != nullptr) std::memcpy(p, at, 12);
        const float x = p[0] - rio_eye[0], y = p[1] - rio_eye[1], z = p[2] - rio_eye[2];
        fine = (std::fabs(p[0]) < 1500 && std::fabs(p[1]) < 1500) || x * x + y * y + z * z < 6.25e6f;          // counted from the car's own middle: no way to know
        if (fine) key = Mix(key, "lamps...", 8);
    }
    auto found = shapes.find(key);
    if (found == shapes.end()) {
        Shape shape;
        if (shapes.size() >= 700) {                          // the one that was not seen for longest gives its buffers
            auto old = std::min_element(shapes.begin(), shapes.end(), [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
            shape = old->second;
            shapes.erase(old);
        } else { arrays(1, &shape.array); names(1, &shape.corners); }
        shape.state = 0; shape.model = model_key; shape.count = fine ? static_cast<int>(model.parts.index.size()) : model.count;
        array(shape.array);
        bind(0x8892, shape.corners);
        bind(0x8893, fine ? model.parts_index : model.index);
        const int at[3] = {paint.place, paint.normal, paint.picture};
        for (int i = 0; i < 3; ++i) { enable(static_cast<unsigned>(at[i])); pointer(static_cast<unsigned>(at[i]), kSize[i], 0x1406, 0, 32, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(kAt[i]))); }
        array(0);
        found = shapes.emplace(key, shape).first;
        bind(0x8892, bound);
    }
    Shape& shape = found->second;
    shape.used = tick;
    if (shape.state != state_now) {
        shape.state = state_now;
        const std::vector<rio_round::Corner>* from = &model.corners;
        if (moving) {
            if (!read(model.corners, false)) return false;
            ready.resize(static_cast<std::size_t>(fine ? model.parts.out() : model.plan.out()));
            rio_round::Apply(model.plan, model.corners.data(), ready.data());
            if (fine) rio_parts::Apply(model.parts, ready.data());
            from = &ready;
        }
        bind(0x8892, shape.corners);
        fill(0x8892, static_cast<std::ptrdiff_t>(from->size() * 32), from->data(), moving ? 0x88E0 : 0x88E4);
        bind(0x8892, bound);
    }
    array(shape.array);
    draw(4, shape.count, 0x1403, nullptr);
    array(0);
    return true;
}
}  // namespace rio_vehicles

/** A draw of the city whose corners are in the buffer already: only its indices are sent. */
bool DrawStatic(HleCall& call, const std::shared_ptr<GlesState>& state, unsigned int mode, int count, unsigned int type, const void* indices, std::uint64_t max_index) {
    if (!rio_static_on || !g_rio_city_now || type != 0x1403 || count < 3 || max_index > 0xffff || (reinterpret_cast<std::uintptr_t>(indices) & 1) != 0 || !g_rio_ring.load(std::memory_order_relaxed)) return false;
    thread_local CityBuffer city;
    if (!city.Ready()) return false;
    static const auto attrib_pointer = Gl<void (*)(unsigned int, int, unsigned int, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto draw = Gl<void (*)(unsigned int, int, unsigned int, const void*)>("glDrawElements");
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    if (attrib_pointer == nullptr || draw == nullptr || bind == nullptr) return false;
    struct Attrib { unsigned int index; GlesState::ClientArray array; int stream; };
    std::array<Attrib, 16> attribs;
    std::array<rio_static::Stream, 8> streams;
    int attrib_count = 0, stream_count = 0;
    unsigned int bound = 0;
    {
        const std::lock_guard lock(state->mutex);
        bound = state->array_buffer;
        for (unsigned int i = 0; i < state->attribs.size(); ++i) {
            const GlesState::ClientArray& array = state->attribs[i];
            if (!array.enabled) continue;
            const std::size_t element = AttributeElementSize(array.type) * static_cast<std::size_t>(std::max(array.size, 0));
            if (array.buffer != 0 || array.integer || element == 0 || array.stride < 0) return false;
            const std::uint32_t stride = array.stride > 0 ? static_cast<std::uint32_t>(array.stride) : static_cast<std::uint32_t>(element);
            if ((stride & 3) != 0 || stride < 8 || stride > 64 || (array.pointer & 3) != 0) return false;
            int stream = -1;
            for (int k = 0; k < stream_count; ++k) {
                rio_static::Stream& s = streams[k];
                const std::uint32_t low = std::min(s.base, array.pointer), high = std::max(s.base, array.pointer);
                if (s.stride == stride && high - low < stride) { s.base = low; stream = k; break; }
            }
            if (stream < 0) {
                if (stream_count == static_cast<int>(streams.size())) return false;
                stream = stream_count++;
                streams[stream].base = array.pointer; streams[stream].stride = stride;
            }
            attribs[attrib_count++] = {i, array, stream};
        }
    }
    if (attrib_count == 0) return false;
    const std::size_t corners = (max_index / rio_static::kPiece + 1) * rio_static::kPiece;
    for (int k = 0; k < stream_count; ++k) {
        streams[k].data = call.Mapped(streams[k].base, corners * streams[k].stride);
        if (streams[k].data == nullptr) return false;
    }
    for (int i = 0; i < attrib_count; ++i) {                 // every value of a corner lies inside its own step
        const Attrib& a = attribs[i];
        if (a.array.pointer - streams[a.stream].base + AttributeElementSize(a.array.type) * static_cast<std::size_t>(a.array.size) > streams[a.stream].stride) return false;
    }
    const std::uint32_t picture = g_rio_pictures.load(std::memory_order_relaxed);
    if (!city.store.Place(streams.data(), stream_count, static_cast<const std::uint16_t*>(indices), count, static_cast<std::uint32_t>(max_index), picture)) return false;
    DrawRing& ring = Ring();
    std::size_t ring_at = 0;
    std::byte* const to = ring.Take(static_cast<std::size_t>(count) * 2, &ring_at);
    if (to == nullptr) return false;
    std::memcpy(to, indices, static_cast<std::size_t>(count) * 2);
    bind(0x8892, city.Name());
    bind(0x8893, ring.Name());
    std::uint32_t stale = 0;
    for (int i = 0; i < attrib_count; ++i) {
        const Attrib& a = attribs[i];
        const rio_static::Stream& s = streams[a.stream];
        attrib_pointer(a.index, a.array.size, a.array.type, a.array.normalized ? 1 : 0, static_cast<int>(s.stride), reinterpret_cast<const void*>(s.at + (a.array.pointer - s.base)));
        stale |= 1u << a.index;
    }
    draw(mode, count, type, reinterpret_cast<const void*>(ring_at));
    bind(0x8893, 0);
    bind(0x8892, bound);
    {
        const std::lock_guard lock(state->mutex);
        state->stale |= stale;
    }
    return true;
}

bool DrawCompact(HleCall& call, const std::shared_ptr<GlesState>& state, unsigned int mode, int count,
                 unsigned int type, const void* indices, std::uint64_t max_index) {
    if (type != 0x1403 || count < 3 || count > 65535 || max_index > 0xffff ||
        max_index + 1 <= static_cast<std::uint64_t>(count) * 2 || (reinterpret_cast<std::uintptr_t>(indices) & 1) != 0) {
        return false;
    }
    static const auto attrib_pointer =
        Gl<void (*)(unsigned int, int, unsigned int, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto draw = Gl<void (*)(unsigned int, int, unsigned int, const void*)>("glDrawElements");
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    if (attrib_pointer == nullptr || draw == nullptr || bind == nullptr) {
        return false;
    }
    struct Attrib {
        unsigned int index;
        GlesState::ClientArray array;
        int stream;
    };
    struct Stream {
        std::uint32_t base;
        std::uint32_t end;
        std::uint32_t stride;
        const std::byte* data;
        std::size_t at;
        std::size_t width;
    };
    std::array<Attrib, 16> attribs;
    std::array<Stream, 16> streams;
    int attrib_count = 0;
    int stream_count = 0;
    unsigned int bound = 0;
    {
        const std::lock_guard lock(state->mutex);
        bound = state->array_buffer;
        for (unsigned int i = 0; i < state->attribs.size(); ++i) {
            const GlesState::ClientArray& array = state->attribs[i];
            if (!array.enabled) {
                continue;
            }
            const std::size_t element = AttributeElementSize(array.type) * static_cast<std::size_t>(std::max(array.size, 0));
            if (array.buffer != 0 || array.integer || element == 0 || array.stride < 0) {
                return false;
            }
            const std::uint32_t stride = array.stride > 0 ? static_cast<std::uint32_t>(array.stride)
                                                          : static_cast<std::uint32_t>(element);
            const std::uint32_t end = array.pointer + static_cast<std::uint32_t>(element);
            int stream = -1;
            for (int k = 0; k < stream_count; ++k) {
                Stream& s = streams[k];
                const std::uint32_t low = std::min(s.base, array.pointer);
                const std::uint32_t high = std::max(s.end, end);
                if (s.stride == stride && high - low <= stride) {
                    s.base = low;
                    s.end = high;
                    stream = k;
                    break;
                }
            }
            if (stream < 0) {
                stream = stream_count++;
                streams[stream] = {array.pointer, end, stride, nullptr, 0, 0};
            }
            attribs[attrib_count++] = {i, array, stream};
        }
    }
    if (attrib_count == 0) {
        return false;
    }
    std::uint64_t before = 0;
    for (int k = 0; k < stream_count; ++k) {
        Stream& s = streams[k];
        const std::size_t span = max_index * s.stride + (s.end - s.base);
        s.data = call.Mapped(s.base, span);
        if (s.data == nullptr) {
            return false;
        }
        s.width = (s.end - s.base + 3) & ~std::size_t{3};
        // The rounding must not read past the last vertex.
        if (s.width > s.end - s.base && call.Mapped(s.base, max_index * s.stride + s.width) == nullptr) {
            return false;
        }
        before += span;
    }

    if (rio_clock2.on) rio_clock2.In(RioParts2::kGather);
    thread_local std::vector<std::uint32_t> seen(65536, 0);  // round << 16 | new number
    thread_local std::uint32_t round = 0;
    thread_local std::vector<std::uint16_t> used(65536);
    thread_local std::vector<std::uint16_t> renumbered(65536);
    thread_local std::vector<std::byte> packed;
    if (++round > 0xffff) {
        std::fill(seen.begin(), seen.end(), 0u);
        round = 1;
    }
    const std::uint16_t* source = static_cast<const std::uint16_t*>(indices);
    std::uint32_t vertices = 0;
    for (int i = 0; i < count; ++i) {
        const std::uint16_t index = source[i];
        std::uint32_t entry = seen[index];
        if ((entry >> 16) != round) {
            entry = round << 16 | vertices;
            seen[index] = entry;
            used[vertices++] = index;
        }
        renumbered[i] = static_cast<std::uint16_t>(entry);
    }
    std::size_t total = 0;
    for (int k = 0; k < stream_count; ++k) {
        streams[k].at = total;
        total += (streams[k].width * vertices + 15) & ~std::size_t{15};
    }
    DrawRing& ring = Ring();
    std::size_t ring_at = 0;
    const std::size_t index_at = total;
    std::byte* const direct = g_rio_ring.load(std::memory_order_relaxed)
                                  ? ring.Take(total + static_cast<std::size_t>(count) * 2, &ring_at) : nullptr;
    if (direct == nullptr && packed.size() < total) {
        packed.resize(total * 2);
    }
    std::byte* const target = direct != nullptr ? direct : packed.data();
    for (int k = 0; k < stream_count; ++k) {
        const Stream& s = streams[k];
        std::byte* out = target + s.at;
        switch (s.width) {
            case 4: GatherFixed<1>(out, s.data, s.stride, used.data(), vertices); break;
            case 8: GatherFixed<2>(out, s.data, s.stride, used.data(), vertices); break;
            case 12: GatherFixed<3>(out, s.data, s.stride, used.data(), vertices); break;
            case 16: GatherFixed<4>(out, s.data, s.stride, used.data(), vertices); break;
            case 20: GatherFixed<5>(out, s.data, s.stride, used.data(), vertices); break;
            case 24: GatherFixed<6>(out, s.data, s.stride, used.data(), vertices); break;
            case 28: GatherFixed<7>(out, s.data, s.stride, used.data(), vertices); break;
            case 32: GatherFixed<8>(out, s.data, s.stride, used.data(), vertices); break;
            case 36: GatherFixed<9>(out, s.data, s.stride, used.data(), vertices); break;
            default:
                for (std::uint32_t i = 0; i < vertices; ++i) {
                    std::memcpy(out + i * s.width, s.data + used[i] * static_cast<std::size_t>(s.stride), s.width);
                }
        }
    }
    if (direct != nullptr) {
        std::memcpy(direct + index_at, renumbered.data(), static_cast<std::size_t>(count) * 2);
    }
    if (rio_clock2.on) rio_clock2.Out(RioParts2::kGather);
    if (direct != nullptr) {
        bind(0x8892, ring.Name());
        bind(0x8893, ring.Name());
        std::uint32_t stale = 0;
        for (int i = 0; i < attrib_count; ++i) {
            const Attrib& a = attribs[i];
            const Stream& s = streams[a.stream];
            attrib_pointer(a.index, a.array.size, a.array.type, a.array.normalized ? 1 : 0, static_cast<int>(s.width),
                           reinterpret_cast<const void*>(ring_at + s.at + (a.array.pointer - s.base)));
            stale |= 1u << a.index;
        }
        draw(mode, count, type, reinterpret_cast<const void*>(ring_at + index_at));
        bind(0x8893, 0);
        bind(0x8892, bound);
        {
            const std::lock_guard lock(state->mutex);
            state->stale |= stale;
        }
        g_rio_compact_draws.fetch_add(1, std::memory_order_relaxed);
        g_rio_compact_before.fetch_add(before, std::memory_order_relaxed);
        g_rio_compact_after.fetch_add(total, std::memory_order_relaxed);
        return true;
    }
    if (bound != 0) {
        bind(0x8892, 0);
    }
    for (int i = 0; i < attrib_count; ++i) {
        const Attrib& a = attribs[i];
        const Stream& s = streams[a.stream];
        attrib_pointer(a.index, a.array.size, a.array.type, a.array.normalized ? 1 : 0, static_cast<int>(s.width),
                       packed.data() + s.at + (a.array.pointer - s.base));
    }
    draw(mode, count, type, renumbered.data());
    for (int i = 0; i < attrib_count; ++i) {
        const Attrib& a = attribs[i];
        const Stream& s = streams[a.stream];
        attrib_pointer(a.index, a.array.size, a.array.type, a.array.normalized ? 1 : 0, a.array.stride,
                       s.data + (a.array.pointer - s.base));
    }
    if (bound != 0) {
        bind(0x8892, bound);
    }
    g_rio_compact_draws.fetch_add(1, std::memory_order_relaxed);
    g_rio_compact_before.fetch_add(before, std::memory_order_relaxed);
    g_rio_compact_after.fetch_add(total, std::memory_order_relaxed);
    return true;
}

// Revival: what each draw makes the driver copy. While the profiler runs, every client-side array a draw reads is
// noted with its size, whether its contents changed since the last draw, and who drew it.
struct DrawNote {
    std::uint64_t bytes = 0;
    std::uint32_t draws = 0;
    std::uint32_t changed = 0;
    std::uint64_t hash = 0;
    std::uint32_t length = 0;
    bool index = false;
    std::string caller;
};
std::mutex g_draw_mutex;
std::unordered_map<std::uint32_t, DrawNote> g_draw_notes;
std::atomic<std::uint32_t> g_draws{0};

void NoteArray(HleCall& call, std::uint32_t address, std::size_t length, bool index) {
    const std::byte* data = call.Mapped(address, length);
    if (data == nullptr || length == 0) {
        return;
    }
    std::uint64_t hash = 1469598103934665603ull;
    for (std::size_t i = 0; i + 8 <= length; i += 8) {
        std::uint64_t word;
        std::memcpy(&word, data + i, 8);
        hash = (hash ^ word) * 1099511628211ull;
    }
    const std::lock_guard lock(g_draw_mutex);
    DrawNote& note = g_draw_notes[address];
    if (note.draws != 0 && (note.hash != hash || note.length != length)) {
        ++note.changed;
    }
    if (note.draws == 0) {
        note.index = index;
        if (A32Machine* machine = CurrentGuestMachine()) {
            int named = 0;
            std::string last;
            for (std::uint32_t from : machine->GuestReturnAddresses(machine->Reg(13), 0x500)) {
                const std::string name = DescribeGuestAddress(from);
                const auto open = name.find('(');
                const std::string text = open != std::string::npos ? name.substr(open + 1, 60) : name;
                if (text != last && text.find("video::") == std::string::npos) {
                    note.caller += text + " < ";
                    if (++named == 4) {
                        break;
                    }
                }
                last = text;
            }
        }
    }
    note.hash = hash;
    note.length = static_cast<std::uint32_t>(length);
    note.bytes += length;
    ++note.draws;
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
    if (element == 2 && (reinterpret_cast<std::uintptr_t>(indices) & 1) == 0) {
        // Every draw of the city comes through here; this form vectorizes.
        const auto* shorts = reinterpret_cast<const std::uint16_t*>(indices);
        std::uint16_t top = 0;
        for (int i = 0; i < count; ++i) {
            top = std::max(top, shorts[i]);
        }
        *max_index = top;
        return true;
    }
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

// The buffer the container believes is bound to target, in the terms the guest
// uses. Never called while the state mutex is already held elsewhere in a way
// that matters: every caller takes the lock around it.
std::uint32_t TrackedBinding(const GlesState& state, unsigned int target) {
    const auto found = state.bindings.find(target);
    if (found != state.bindings.end()) {
        return found->second;
    }
    switch (target) {
        case 0x8892:  // GL_ARRAY_BUFFER
            return state.array_buffer;
        case 0x8893:  // GL_ELEMENT_ARRAY_BUFFER
            return state.element_buffer;
        case 0x88ec:  // GL_PIXEL_UNPACK_BUFFER
            return state.unpack_buffer;
        case 0x88eb:  // GL_PIXEL_PACK_BUFFER
            return state.pack_buffer;
        default:
            return 0;
    }
}

// Records what the driver has bound to target. The caller holds the state mutex.
void SetTrackedBinding(GlesState& state, unsigned int target, std::uint32_t buffer) {
    state.bindings[target] = buffer;
    switch (target) {
        case 0x8892:  // GL_ARRAY_BUFFER
            state.array_buffer = buffer;
            break;
        case 0x8893:  // GL_ELEMENT_ARRAY_BUFFER
            state.element_buffer = buffer;
            break;
        case 0x88ec:  // GL_PIXEL_UNPACK_BUFFER
            state.unpack_buffer = buffer;
            break;
        case 0x88eb:  // GL_PIXEL_PACK_BUFFER
            state.pack_buffer = buffer;
            break;
        default:
            break;
    }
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

// The mapping the guest means by glUnmapBuffer(target) or
// glFlushMappedBufferRange(target): the range on the buffer bound to that target
// and, when the engine unmapped without rebinding, the only range still open on
// the target. The caller holds the state mutex.
bool FindMapping(GlesState& state, unsigned int target, GlesState::Mapping* mapping,
                 unsigned int* owner) {
    const std::uint32_t buffer = TrackedBinding(state, target);
    const auto found = state.mappings.find(buffer);
    if (found != state.mappings.end()) {
        *mapping = found->second;
        *owner = found->first;
        return true;
    }
    for (const auto& entry : state.mappings) {
        if (entry.second.target == target) {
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
void UploadMappedRange(HleRegistry& registry, GlesState& state, unsigned int target,
                       const GlesState::Mapping& mapping, std::intptr_t offset,
                       std::intptr_t length) {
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
    std::uint32_t current = 0;
    {
        const std::lock_guard lock(state.mutex);
        current = TrackedBinding(state, target);
    }
    const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    const bool rebind = bind != nullptr && mapping.buffer != 0 && current != mapping.buffer;
    if (rebind) {
        bind(target, mapping.buffer);
    }
    upload(target, mapping.offset + offset, length, bytes + offset);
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
        std::uint32_t unpack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            unpack_buffer = state->unpack_buffer;
        }
        if (unpack_buffer != 0) {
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
        // The store is owned by GlesState and is written by glPixelStorei and
        // glBindBuffer from whichever thread the guest runs them on: read it
        // under the same lock those handlers take, once, and work from the
        // snapshot. UnpackStoreLocked() expects that lock to be held.
        {
            const std::lock_guard lock(state->mutex);
            saved_ = UnpackStoreLocked(*state);
            buffer_ = state->unpack_buffer;
        }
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
};

// ETC1 (GL_ETC1_RGB8_OES). The container decodes it instead of forwarding it,
// which is what makes the advertised name true on a driver that has no ETC1 of
// its own: old games ship ETC1 pages and a newer GPU need not accept them.
constexpr unsigned kEtc1Rgb8Oes = 0x8d64;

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

void MatchUniformPrecision(unsigned int program, void (*link)(unsigned int));

// ---- revival: program binary cache ---------------------------------------
// Gangstar Rio creates and links the same programs again whenever the streamer
// swaps materials in, and every link is a 10-20 ms stall on the GL thread, so
// a burst of a dozen is a visible hitch while driving. Each linked program's
// binary is kept, in memory and under the app's cache directory, keyed by its
// stage sources and attribute bindings; a later link of the same sources loads
// the binary instead. Compiling a shader is deferred to the link that needs
// it, so a cache hit compiles nothing at all. A binary the driver refuses
// (another driver version) falls back to the guest's own compile and link.
// -1 untested, 1 the driver takes ETC1 blocks as ETC2, 0 it refused them.
std::atomic<int> rio_etc2{-1};
int RioEtc2State() { return rio_etc2.load(std::memory_order_relaxed); }
template <typename Upload>
bool RioEtc2Upload(Upload&& upload) {
    if (rio_etc2.load(std::memory_order_relaxed) == 1) {
        upload();
        return true;
    }
    static const auto get_error = Gl<unsigned int (*)(void)>("glGetError");
    if (get_error == nullptr) {
        rio_etc2.store(0, std::memory_order_relaxed);
        return false;
    }
    for (int i = 0; i < 8 && get_error() != 0; ++i) {}
    upload();
    const unsigned int error = get_error();
    rio_etc2.store(error == 0 ? 1 : 0, std::memory_order_relaxed);
    ARMBAT_LOG_INFO("Armbat", "textures: ETC1 as ETC2 %s (0x%x)",
                    error == 0 ? "accepted, no CPU decode" : "refused, decoding", error);
    return error == 0;
}
std::atomic<A32Machine*> rio_render_machine{nullptr};
std::atomic<std::uint32_t> rio_onfoot_beat{0};
std::atomic<std::uint32_t> rio_vehicle{0};
std::atomic<std::uint32_t> rio_vehicle_beat{0};
std::uint32_t RioVehicle() { return rio_vehicle.load(std::memory_order_relaxed); }
std::uint32_t RioVehicleBeat() { return rio_vehicle_beat.load(std::memory_order_relaxed); }
std::atomic<int> rio_stick_radius{0};
std::uint32_t RioOnFootBeat() { return rio_onfoot_beat.load(std::memory_order_relaxed); }
// One line per array, largest total first, and the totals per frame.
void RioDrawReport(int frames) {
    std::unordered_map<std::uint32_t, DrawNote> notes;
    {
        const std::lock_guard lock(g_draw_mutex);
        notes.swap(g_draw_notes);
    }
    const std::uint32_t draws = g_draws.exchange(0);
    std::uint64_t still[2] = {0, 0};
    std::uint64_t moving[2] = {0, 0};
    std::map<std::string, std::uint64_t> callers;
    std::vector<const DrawNote*> order;
    for (const auto& [address, note] : notes) {
        (note.changed * 20 > note.draws ? moving : still)[note.index ? 1 : 0] += note.bytes;
        callers[std::string(note.changed * 20 > note.draws ? "moving " : "still ") + (note.index ? "index " : "vertex ") +
                note.caller] += note.bytes;
    }
    const double kb = 1024.0 * std::max(frames, 1);
    ARMBAT_LOG_INFO("RioProf", "draws %.0f a frame; copied KB a frame: vertex still %.0f moving %.0f, index still %.0f moving %.0f, %zu arrays",
                    static_cast<double>(draws) / std::max(frames, 1), still[0] / kb, moving[0] / kb, still[1] / kb,
                    moving[1] / kb, notes.size());
    std::vector<std::pair<std::uint64_t, std::string>> sorted;
    for (const auto& [name, bytes] : callers) {
        sorted.emplace_back(bytes, name);
    }
    std::sort(sorted.rbegin(), sorted.rend());
    for (std::size_t i = 0; i < sorted.size() && i < 25; ++i) {
        ARMBAT_LOG_INFO("RioProf", "copy %7.1f KB %s", sorted[i].first / kb, sorted[i].second.c_str());
    }
}

int RioStickRadius() { return rio_stick_radius.load(std::memory_order_relaxed); }
A32Machine* RioRenderMachine() { return rio_render_machine.load(std::memory_order_relaxed); }

// ---- revival: the controller ----------------------------------------------
// The app writes the state of the pad here; the game asks for it once a frame
// (glPixelStorei 0x52490006 with the address of twelve words, see tools/pad).
struct RioPadState {
    std::atomic<std::uint32_t> on{0}, keys{0}, play{0};
    std::atomic<float> lx{0}, ly{0}, rx{0}, ry{0}, lt{0}, rt{0};
};
RioPadState rio_pad;
std::uint32_t RioPad(bool on, float lx, float ly, float rx, float ry, float lt, float rt,
                     std::uint32_t keys) {
    rio_pad.lx = lx; rio_pad.ly = ly; rio_pad.rx = rx; rio_pad.ry = ry;
    rio_pad.lt = lt; rio_pad.rt = rt; rio_pad.keys = keys; rio_pad.on = on ? 1u : 0u;
    return rio_pad.play.load(std::memory_order_relaxed);
}
void RioPadFrame(std::byte* raw) {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.05f);
    last = now;
    std::uint32_t play = 0;
    std::memcpy(&play, raw, 4);
    rio_pad.play.store(play, std::memory_order_relaxed);
    const std::uint32_t on = rio_pad.on, keys = rio_pad.keys;
    const float v[6] = {rio_pad.lx, rio_pad.ly, rio_pad.rx * dt, rio_pad.ry * dt,
                        rio_pad.lt, rio_pad.rt};   // the right stick comes in degrees a second
    std::memcpy(raw + 4, &on, 4);
    std::memcpy(raw + 8, v, sizeof(v));
    std::memcpy(raw + 32, &keys, 4);
}

// ---- revival: how full the streets are -------------------------------------
// files/rio_budget: no file or 0 = 100, 1 to 150 = that much, nothing changes by itself any more (his wish, 28 Dec) (50 = middle, 100 = full, 150 = crowded), below 0 = the game's own limits.
RioBudget rio_budget;
std::atomic<int> rio_budget_fixed{0}, rio_budget_cars{0};     // a second number in the file = the cars, else they go by the first; 1 = nobody
std::atomic<float> rio_budget_level{0.5f};
std::string RioClockPath();
std::string RioFile(const char* name);
std::atomic<bool> rio_clean{false};
bool rio_dome = false, rio_dome_mask = true;   // between the marks 64 and 32: what the game asks of glDepthMask waits
bool rio_past_world = false;            // the world of this picture is drawn, what follows is the game's buttons
bool rio_posts_on = true;                                         // files/rio_posts: 0 = no sharp shadows of lampposts
float rio_grain = 1;                                              // files/rio_grain: 0 = the ground up close as the game has it
bool RioPostsOn() { return rio_posts_on; }
void RioSheetsFrame();
void RioWallsFrame();
void RioOrderFrame();
void RioBudgetFrame(float target) {     // the frame thread, once a frame
    RioSheetsFrame();
    RioWallsFrame();
    RioOrderFrame();
    static auto last = std::chrono::steady_clock::now();
    static double cpu_last = 0;
    static float checked = 1e9f, logged = 0;
    rio_past_world = rio_dome = false;
    const auto now = std::chrono::steady_clock::now();
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    const double cpu = ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
    const float dt = std::chrono::duration<float, std::milli>(now - last).count();
    static float extra = 0, slow = 0;      // files/rio_slow: this many percent more work a frame, to see here what a slower phone does
    const float real = static_cast<float>(cpu - cpu_last) - extra;
    const bool window = rio_budget.Frame(dt, static_cast<float>(cpu - cpu_last), std::max(target, 11.0f));
    last = now; cpu_last = cpu;
    if ((checked += dt) > 2000.0f) {
        checked = 0;
        std::string path = RioClockPath();
        path.replace(path.rfind('/') + 1, std::string::npos, "rio_budget");
        int value = 0, cars = 0;
        if (std::FILE* f = std::fopen(path.c_str(), "r")) {
            const int got = std::fscanf(f, "%d %d", &value, &cars);
            if (got < 1) value = 0;
            if (got < 2) cars = value;
            std::fclose(f);
        }
        rio_budget_fixed = value; rio_budget_cars = cars;
        { std::FILE* f = std::fopen(RioFile("rio_grain").c_str(), "r"); float g = 1; if (f != nullptr) { if (std::fscanf(f, "%f", &g) != 1) g = 1; std::fclose(f); } rio_grain = std::clamp(g, 0.0f, 2.0f); f = std::fopen(RioFile("rio_static").c_str(), "r"); int keep = 1; if (f != nullptr) { if (std::fscanf(f, "%d", &keep) != 1) keep = 1; std::fclose(f); } rio_static_on = keep != 0; }
        { std::FILE* f = std::fopen(RioFile("rio_posts").c_str(), "r"); int on = 1; if (f != nullptr) { if (std::fscanf(f, "%d", &on) != 1) on = 1; std::fclose(f); } rio_posts_on = on != 0; }
        { std::FILE* f = std::fopen(RioFile("rio_clean").c_str(), "r"); rio_clean = f != nullptr; if (f != nullptr) std::fclose(f); }
        if (std::FILE* f = std::fopen(RioFile("rio_record").c_str(), "r")) {
            int seconds = 0;
            if (std::fscanf(f, "%d", &seconds) != 1) seconds = 0;
            std::fclose(f); std::remove(RioFile("rio_record").c_str());
            if (rio_sound::record_path.empty()) rio_sound::record_path = RioFile("rio_record.pcm");
            rio_sound::record = seconds;
        }
        slow = 0;
        if (std::FILE* f = std::fopen(RioFile("rio_slow").c_str(), "r")) {
            if (std::fscanf(f, "%f", &slow) != 1) slow = 0;
            std::fclose(f);
        }
    }
    rio_budget_level = rio_budget.level;
    if (window && ++logged >= 5) {
        logged = 0;
        ARMBAT_LOG_INFO("RioBudget", "level=%.2f fixed=%d frame=%.1f work=%.1f target=%.1f", rio_budget.level,
                        rio_budget_fixed.load(), rio_budget.last_avg, rio_budget.last_work, target);
    }
    extra = 0;
    if (slow > 0 && real > 0 && real < 100.0f) {
        extra = real * std::min(slow, 400.0f) / 100.0f;
        timespec t{};
        do clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); while (t.tv_sec * 1e3 + t.tv_nsec / 1e6 < cpu + extra);
    }
}
void RioBudgetApply(std::byte* perf) {  // gPhonePerf, every frame of play: total, people, parked, driving at +0x8c
    static int own[4];
    static bool known = false;
    if (perf == nullptr) return;
    if (!known) { std::memcpy(own, perf + 0x8c, sizeof(own)); known = true; }
    const int fixed = rio_budget_fixed;
    int now[4] = {own[0], own[1], own[2], own[3]};
    if (fixed >= 0) {
        const bool driving = rio_vehicle.load(std::memory_order_relaxed) != 0;
        const int cars = rio_budget_cars;
        const auto a = RioBudget::For(fixed > 0 ? fixed / 100.0f : 1.0f, driving), b = RioBudget::For(cars > 0 ? cars / 100.0f : 1.0f, driving);
        now[1] = fixed == 1 ? 0 : a.people; now[2] = cars == 1 ? 0 : b.parked; now[3] = cars == 1 ? 0 : b.driving;
        // Experimental (his wish, 30 Dec): up to ten times full streets. 100 = 30 people, 17 driving, 12 parked.
        if (fixed > 150) now[1] = 30 * std::min(fixed, 1000) / 100;
        if (cars > 150) { now[2] = 12 * std::min(cars, 1000) / 100; now[3] = 17 * std::min(cars, 1000) / 100; }
        now[0] = now[1] + now[2] + now[3] + 2;
    }
    std::memcpy(perf + 0x8c, now, sizeof(now));
}

// ---- revival: picture size and textures ------------------------------------
// The game starts at full size (tools/quality.py). files/rio_quality, "scale mip" (1.0 0 = everything),
// is written by the menu's presets.
std::string RioFile(const char* name) {
    std::string path = RioClockPath();
    return path.replace(path.rfind('/') + 1, std::string::npos, name);
}
std::atomic<float> rio_scale{1.0f};
std::atomic<int> rio_mip{0};
void RioQualityApply(std::byte* perf) {
    if (perf == nullptr) return;
    float scale = 1.0f;
    int mip = 0;
    if (std::FILE* f = std::fopen(RioFile("rio_quality").c_str(), "r")) {
        char who[8] = "";
        if (std::fscanf(f, "%f %d %7s", &scale, &mip, who) < 1) scale = 1.0f;
        std::fclose(f);
    }
    // The app says how much of the picture the screen can show at all (GuestLauncher.virtualSize): never draw more than that.
    float panel = 1.0f;
    if (std::FILE* f = std::fopen(RioFile("rio_panel").c_str(), "r")) {
        if (std::fscanf(f, "%f", &panel) < 1 || !(panel >= 0.1f && panel <= 1.0f)) panel = 1.0f;
        std::fclose(f);
    }
    scale = std::clamp(std::min(scale, panel), 0.25f, 1.0f);           // the preset of 2011 has 0.6, all others 1: they take what the app says
    mip = std::clamp(mip, 0, 2);
    std::memcpy(perf + 0x64, &scale, 4);
    std::memcpy(perf + 0x6c, &mip, 4);
    rio_scale = scale;
    rio_mip = mip;
    ARMBAT_LOG_INFO("RioQuality", "picture %.2f, textures skip %d", static_cast<double>(scale), mip);
}
// ---- revival: shadows that move with the sun -------------------------------
// files/rio_light holds a light picture for every district and every hour of daylight (tools/shadows/all.py) and one for the night, in the game's own file
// format: 128 bytes, then ETC1 blocks, all sizes down to 1 x 1. The game library (tools/squad/squad.c, lightset()) names the two textures of each district,
// one for even and one for odd hours, and fades between them. The one that is not seen gets the picture of the next hour, a slice a frame.
float rio_sun_hour = 0;                 // the hour of the light pictures, 0 = the painted ones are on
struct RioLightList {
    std::uint32_t on, n;
    float hour, weight;
    struct { std::uint32_t name, high, low, odd; } t[24];
};
class RioLight {
public:
    void Frame(HleCall& call, RioLightList* list) {
        const auto now = std::chrono::steady_clock::now();
        if (now - checked_ > std::chrono::seconds(2)) {
            checked_ = now;
            struct stat info {};
            on_ = ::stat(RioFile("rio_light/ready").c_str(), &info) == 0 && RioEtc2State() == 1 && ::stat(RioFile("rio_light_off").c_str(), &info) != 0;
        }
        const std::uint32_t n = std::min<std::uint32_t>(list->n, 24);
        list->on = on_ ? 1 : 0;
        rio_sun_hour = on_ ? list->hour : 0;
        if (!on_ || n == 0) return;
        const int hour = static_cast<int>(list->hour) % 24;
        const int even = (hour & 1 ? hour + 1 : hour) % 24, odd = hour & 1 ? hour : hour + 1;
        if (job_.texture != 0) { Slice(); return; }
        for (std::uint32_t k = 0; k < n; ++k) {
            const auto& t = list->t[(at_ + k) % n];
            const std::string* district = Name(call, t.name);
            if (district == nullptr) continue;
            const int skip = std::max(t.high != 0 ? 0 : 2, rio_mip.load());                // far away: the 512 x 512 one will do
            if (t.high != 0 && Want(t.high, File(*district, even), skip)) { at_ = (at_ + k) % n; return; }
            if (t.odd != 0 && Want(t.odd, File(*district, odd), skip)) { at_ = (at_ + k) % n; return; }
            if (t.high == 0 && t.low != 0 && Want(t.low, File(*district, even), skip)) { at_ = (at_ + k) % n; return; }
        }
    }
    void Forget(unsigned int texture) {
        has_.erase(texture);
        if (job_.texture == texture) job_ = {};
    }
    bool Any() const { return !has_.empty() || job_.texture != 0; }

private:
    struct Has { std::string file; int skip; };
    struct Job { unsigned int texture = 0; std::string file; int skip = 0, row = 0; std::shared_ptr<std::vector<char>> data; };
    using Data = std::shared_ptr<std::vector<char>>;

    static std::string File(const std::string& district, int hour) {
        char end[16];
        if (hour >= 6 && hour <= 18) std::snprintf(end, sizeof(end), "_%02d.etc", hour);
        else std::snprintf(end, sizeof(end), "_night.etc");
        return district + end;
    }
    const std::string* Name(HleCall& call, std::uint32_t address) {
        std::string text;
        if (address == 0 || !call.ReadCString(address, text, 200)) return nullptr;
        const auto end = text.find("_lightmap0");
        if (end == std::string::npos) return nullptr;
        const auto begin = text.find_last_of("/ )", end);
        name_ = text.substr(begin == std::string::npos ? 0 : begin + 1, end - (begin == std::string::npos ? 0 : begin + 1));
        for (char& c : name_) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return &name_;
    }
    // True when a frame's worth of work was done or is waited for.
    bool Want(unsigned int texture, const std::string& file, int skip) {
        const auto it = has_.find(texture);
        if (it != has_.end() && it->second.file == file && it->second.skip <= skip) return false;
        if (missing_.count(file) != 0) return false;
        const Data data = Load(file);
        if (data == nullptr) return false;                        // still being read: the others meanwhile
        if (data->empty()) { missing_.insert(file); return false; }
        if (it == has_.end() || it->second.skip != skip) {        // new to us, or another size: whole, at once
            Whole(texture, *data, skip);
            has_[texture] = {file, skip};
        } else {
            job_ = {texture, file, skip, 0, data};
            Slice();
        }
        return true;
    }
    Data Load(const std::string& file) {
        const std::lock_guard lock(mutex_);
        for (auto& [name, data] : cache_) if (name == file) return data;
        for (const auto& name : asked_) if (name == file) return nullptr;
        asked_.push_back(file);
        if (!running_) { running_ = true; std::thread([this] { Read(); }).detach(); }
        return nullptr;
    }
    void Read() {
        for (;;) {
            std::string file;
            {
                const std::lock_guard lock(mutex_);
                if (asked_.empty()) { running_ = false; return; }
                file = asked_.front();
            }
            auto data = std::make_shared<std::vector<char>>();
            if (std::FILE* f = std::fopen(RioFile(("rio_light/" + file).c_str()).c_str(), "rb")) {
                std::fseek(f, 0, SEEK_END);
                const long size = std::ftell(f);
                std::rewind(f);
                if (size > 128) {
                    data->resize(static_cast<std::size_t>(size));
                    if (std::fread(data->data(), 1, data->size(), f) != data->size()) data->clear();
                }
                std::fclose(f);
            }
            if (!data->empty() && Bytes(Side(*data), 0) > data->size()) data->clear();
            const std::lock_guard lock(mutex_);
            asked_.erase(asked_.begin());
            cache_.emplace_back(file, data);
            while (cache_.size() > 8) cache_.erase(cache_.begin());
        }
    }
    static int Side(const std::vector<char>& data) {
        int side = 0;
        std::memcpy(&side, data.data() + 12, 4);
        return side >= 4 && side <= 4096 && (side & (side - 1)) == 0 ? side : 1 << 20;
    }
    static std::size_t Level(int side) { const std::size_t b = static_cast<std::size_t>(std::max((side + 3) / 4, 1)); return b * b * 8; }
    static std::size_t Bytes(int side, int levels) {              // where size number `levels` starts; 0 = all of them
        std::size_t at = 128;
        for (int i = 0; side >= 1 && (levels == 0 || i < levels); ++i, side /= 2) at += Level(side);
        return at;
    }
    static std::size_t Start(int side, int level) { return level == 0 ? 128 : Bytes(side, level); }
    template <typename Work> static void With(unsigned int texture, Work&& work) {
        static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
        static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
        static const auto buffer = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
        int before = 0, unpack = 0;
        get(0x8069, &before);
        get(0x88ef, &unpack);                                     // GL_PIXEL_UNPACK_BUFFER_BINDING
        if (unpack != 0) buffer(0x88ec, 0);
        bind(0x0de1, texture);
        work();
        bind(0x0de1, static_cast<unsigned int>(before));
        if (unpack != 0) buffer(0x88ec, static_cast<unsigned int>(unpack));
    }
    static void Whole(unsigned int texture, const std::vector<char>& data, int skip) {
        static const auto image = Gl<void (*)(unsigned int, int, unsigned int, int, int, int, int, const void*)>("glCompressedTexImage2D");
        const int side = Side(data);
        With(texture, [&] {
            for (int level = skip; side >> level >= 1; ++level)
                image(0x0de1, level - skip, 0x9274, side >> level, side >> level, 0, static_cast<int>(Level(side >> level)), data.data() + Start(side, level));
        });
    }
    void Slice() {
        static const auto part = Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, int, const void*)>("glCompressedTexSubImage2D");
        const int side = Side(*job_.data) >> job_.skip, rows = std::min(256, side);
        With(job_.texture, [&] {
            if (job_.row < side) {
                const std::size_t line = static_cast<std::size_t>(side / 4) * 8;
                part(0x0de1, 0, 0, job_.row, side, rows, 0x9274, static_cast<int>(line * (rows / 4)),
                     job_.data->data() + Start(side << job_.skip, job_.skip) + line * (job_.row / 4));
                job_.row += rows;
                return;
            }
            for (int level = 1; side >> level >= 1; ++level)
                part(0x0de1, level, 0, 0, side >> level, side >> level, 0x9274, static_cast<int>(Level(side >> level)),
                     job_.data->data() + Start(side << job_.skip, job_.skip + level));
            job_.row = -1;
        });
        if (job_.row < 0) {
            has_[job_.texture] = {job_.file, job_.skip};
            ARMBAT_LOG_INFO("RioLight", "%s in texture %u", job_.file.c_str(), job_.texture);
            job_ = {};
        }
    }
    bool on_ = false, running_ = false;
    std::chrono::steady_clock::time_point checked_{};
    std::uint32_t at_ = 0;
    std::string name_;
    std::unordered_map<unsigned int, Has> has_;
    std::unordered_set<std::string> missing_;
    Job job_;
    std::mutex mutex_;
    std::vector<std::pair<std::string, Data>> cache_;
    std::vector<std::string> asked_;
};
RioLight& RioLights() { static RioLight* const light = new RioLight; return *light; }

// ---- revival: the cars' pictures at four times the size (rio_sheets.h) ------
struct RioSheetsState {
    rio_sheets::Sheets sheets;
    std::mutex mutex;
    std::unordered_map<unsigned int, int> marks;                  // the game's texture -> which sheet
    unsigned int ours[32] = {};
    bool ready[32] = {};
    std::atomic<bool> any{false}, on{false};
    bool looked = false, able = false;
    int mode = 1;                                                 // files/rio_carpics: 1 = all of it, 2 = not the largest size
    unsigned int staging = 0;
    int again = 0;                                                // loads of a picture that was there already
    void* context = nullptr;
    std::chrono::steady_clock::time_point checked{};
};
RioSheetsState& RioCars() { static RioSheetsState* const one = new RioSheetsState; return *one; }
thread_local unsigned int rio_unit_back[32] = {}, rio_units_back = 0;   // units where the game's own picture was put back for a load
thread_local unsigned int rio_unit = 0, rio_unit_own[32] = {};    // the unit in use; what the game has bound there while ours is in its place
unsigned int RioSheetBind(unsigned int target, unsigned int name) {
    if (target != 0x0de1) return name;
    rio_units_back &= ~(1u << rio_unit);
    rio_unit_own[rio_unit] = 0;
    rio_unit_sheet[rio_unit] = -1;
    RioSheetsState& s = RioCars();
    if (name == 0 || !s.any.load(std::memory_order_relaxed)) return name;
    const std::lock_guard lock(s.mutex);
    const auto it = s.marks.find(name);
    if (it != s.marks.end()) rio_unit_sheet[rio_unit] = it->second;
    if (it == s.marks.end() || !s.on.load(std::memory_order_relaxed) || !s.ready[it->second]) return name;
    rio_unit_own[rio_unit] = name;
    return s.ours[it->second];
}
void RioSheetOwn(unsigned int target) {                           // the game is about to change the texture that it has bound: it must be its own
    if (target != 0x0de1 || rio_unit_own[rio_unit] == 0) return;
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
    bind(0x0de1, rio_unit_own[rio_unit]);
    rio_unit_back[rio_unit] = rio_unit_own[rio_unit];
    rio_units_back |= 1u << rio_unit;
    rio_unit_own[rio_unit] = 0;
}
// Before a draw: the game does not bind a texture again that it believes to be bound. Up to 30 Dec its own small picture stayed in place after it had loaded something into it, so cars changed
// from sharp to coarse and back whenever a new car came into the street.
void RioSheetBack() {
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
    static const auto unit = Gl<void (*)(unsigned int)>("glActiveTexture");
    const unsigned int here = rio_unit;
    for (unsigned int i = 0; rio_units_back != 0 && i < 32; ++i) {
        if ((rio_units_back >> i & 1) == 0) continue;
        rio_units_back &= ~(1u << i);
        const unsigned int name = rio_unit_back[i];
        if (rio_unit != i) { unit(0x84c0 + i); rio_unit = i; }
        if (const unsigned int now = RioSheetBind(0x0de1, name); now != name) bind(0x0de1, now);
    }
    if (rio_unit != here) { unit(0x84c0 + here); rio_unit = here; }
}
void RioSheetGone(unsigned int target) {                          // something else goes into the texture that is bound
    RioSheetsState& s = RioCars();
    if (target != 0x0de1 || !s.any.load(std::memory_order_relaxed)) return;
    static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    int bound = 0;
    get(0x8069, &bound);
    const std::lock_guard lock(s.mutex);
    s.marks.erase(static_cast<unsigned int>(bound));
}
bool RioSheetLoaded(unsigned int target, int level, const void* data, std::size_t size) {       // true = the very same picture is in this texture already: nothing to do
    RioSheetsState& s = RioCars();
    if (target != 0x0de1 || level != 0 || !s.able) return false;
    const std::lock_guard lock(s.mutex);
    const int found = data != nullptr ? s.sheets.Find(data, size) : -1;
    if (found < 0 && s.marks.empty()) return false;
    static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    int bound = 0;
    get(0x8069, &bound);
    if (found < 0) { s.marks.erase(static_cast<unsigned int>(bound)); return false; }
    rio_unit_back[rio_unit] = static_cast<unsigned int>(bound); rio_units_back |= 1u << rio_unit;           // ours from the next draw on, also when the game does not bind it again
    if (const auto it = s.marks.find(static_cast<unsigned int>(bound)); it != s.marks.end() && it->second == found) { ++s.again; return true; }     // two megabytes, up to fifteen times in a row
    s.marks[static_cast<unsigned int>(bound)] = found;
    s.sheets.Ask(found);
    s.any = true;
    ARMBAT_LOG_INFO("RioSheets", "texture %d is sheet %d (%d spared so far)", bound, found, s.again);
    return false;
}
void RioSheetsFrame() {
    RioSheetsState& s = RioCars();
    const auto now = std::chrono::steady_clock::now();
    if (now - s.checked > std::chrono::seconds(2)) {
        s.checked = now;
        int value = 1;
        if (std::FILE* f = std::fopen(RioFile("rio_carpics").c_str(), "r")) { if (std::fscanf(f, "%d", &value) != 1) value = 1; std::fclose(f); }
        s.on = value != 0;
        if (!s.looked && value > 0) s.mode = value;
    }
    const std::lock_guard lock(s.mutex);
    if (!s.looked) {
        s.looked = true;
        static const auto text = Gl<const unsigned char* (*)(unsigned int)>("glGetString");
        static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
        const auto* known = text != nullptr ? reinterpret_cast<const char*>(text(0x1f03)) : nullptr;
        int side = 0;
        get(0x0d33, &side);
        s.able = known != nullptr && std::strstr(known, "texture_compression_astc_ldr") != nullptr && side >= 8192 && s.sheets.Read(RioFile("rio_cars.bin"));
        s.context = CurrentEglContext();
        ARMBAT_LOG_INFO("RioSheets", "%zu sheets, largest texture %d, in use: %d", s.sheets.list.size(), side, s.able ? 1 : 0);
    }
    if (!s.able) return;
    if (void* const here = CurrentEglContext(); here != s.context) {
        s.context = here; s.staging = 0; s.marks.clear(); s.any = false; s.sheets.Forget();
        std::fill(std::begin(s.ready), std::end(s.ready), false); std::fill(std::begin(s.ours), std::end(s.ours), 0u);
        return;
    }
    if (!s.on || !s.any) return;
    rio_sheets::Sheets::Piece piece;
    if (!s.sheets.Next(piece)) return;
    static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    static const auto bind = Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
    static const auto buffer = Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
    static const auto names = Gl<void (*)(int, unsigned int*)>("glGenTextures");
    static const auto room = Gl<void (*)(unsigned int, int, unsigned int, int, int)>("glTexStorage2D");
    static const auto part = Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, int, const void*)>("glCompressedTexSubImage2D");
    static const auto set = Gl<void (*)(unsigned int, unsigned int, int)>("glTexParameteri");
    static const auto error = Gl<unsigned int (*)()>("glGetError");
    if (room == nullptr || part == nullptr) { s.able = false; return; }
    const rio_sheets::Entry& e = s.sheets.list[static_cast<std::size_t>(piece.entry)];
    const unsigned int format = e.block == 4 ? 0x93b0 : e.block == 5 ? 0x93b2 : e.block == 6 ? 0x93b4 : 0x93b7;
    // The tablet's driver takes a large compressed picture in slices without a complaint and shows black (seen 29 Dec 09:09). So the slices are gathered in a buffer in the graphics
    // memory, about a megabyte a picture, and every size is handed over in one go from there.
    static const auto fill = Gl<void (*)(unsigned int, std::intptr_t, const void*, unsigned int)>("glBufferData");
    static const auto fill_part = Gl<void (*)(unsigned int, std::intptr_t, std::intptr_t, const void*)>("glBufferSubData");
    static const auto drop = Gl<void (*)(int, const unsigned int*)>("glDeleteBuffers");
    static const auto buffers = Gl<void (*)(int, unsigned int*)>("glGenBuffers");
    const int skip = s.mode == 2 && e.side > 4096 ? 1 : 0, level = static_cast<int>(piece.level) - skip;
    if (level < 0) return;
    int before = 0, unpack = 0;
    get(0x8069, &before);
    get(0x88ef, &unpack);
    unsigned int& ours = s.ours[piece.entry];
    while (error() != 0) {}
    if (level == 0 && piece.y == 0) {
        names(1, &ours);
        bind(0x0de1, ours);
        room(0x0de1, static_cast<int>(e.levels) - skip, format, static_cast<int>(e.side >> skip), static_cast<int>(e.side >> skip));
        if (const unsigned int bad = error(); bad != 0) { s.able = false; ARMBAT_LOG_INFO("RioSheets", "no room for a picture of %u, error %x", e.side >> skip, bad); }
        set(0x0de1, 0x2801, 0x2703); set(0x0de1, 0x2800, 0x2601); set(0x0de1, 0x2802, 0x2901); set(0x0de1, 0x2803, 0x2901); set(0x0de1, 0x84fe, 4);
        while (error() != 0) {}                                     // the last one, sharper at a slant, not every driver knows
    } else bind(0x0de1, ours);
    if (s.able) {
        const std::uint32_t across = rio_sheets::Blocks(piece.width, e.block), whole = across * across * 16, from = piece.y / e.block * across * 16;
        if (s.staging == 0) buffers(1, &s.staging);
        buffer(0x88ec, s.staging);
        if (piece.y == 0) fill(0x88ec, static_cast<std::intptr_t>(whole), nullptr, 0x88e4);
        fill_part(0x88ec, static_cast<std::intptr_t>(from), static_cast<std::intptr_t>(piece.size), piece.data);
        if (from + piece.size == whole) {
            part(0x0de1, level, 0, 0, static_cast<int>(piece.width), static_cast<int>(piece.width), format, static_cast<int>(whole), nullptr);
            if (const unsigned int bad = error(); bad != 0) { s.able = false; ARMBAT_LOG_INFO("RioSheets", "sheet %d size %d refused, error %x", piece.entry, level, bad); }
        }
    }
    bind(0x0de1, static_cast<unsigned int>(before));
    buffer(0x88ec, static_cast<unsigned int>(unpack));
    if (piece.last && s.able) {
        drop(1, &s.staging); s.staging = 0;
        s.ready[piece.entry] = true; ARMBAT_LOG_INFO("RioSheets", "sheet %d is there, %u x %u", piece.entry, e.side >> skip, e.side >> skip);
    }
}
// ---- revival: what stands behind big walls is not drawn (rio_walls.h) ------
rio_walls::Walls& RioWalls() { static rio_walls::Walls* const one = new rio_walls::Walls; return *one; }
int rio_order_mode = 1;                                           // files/rio_order: 0 = as before, 1 = steady, 2 = steady and counted, 3 = only counted
rio_order::Order (&RioOrders())[4] { static auto* const all = new rio_order::Order[4]; return *reinterpret_cast<rio_order::Order(*)[4]>(all); }     // a picture has more than one list (the mirror, the map): each by itself
int rio_order_list = 0;
unsigned char* rio_order_memory = nullptr;
int rio_draws_named = 0;                         // draws of this picture still to be named in the log
struct RioDrawCounts { int all = 0, cars = 0, city = 0, gathered = 0, pictures = 0; } rio_draws_seen;
void RioOrderFrame() {
    static std::chrono::steady_clock::time_point checked{};
    const auto now = std::chrono::steady_clock::now();
    rio_order_list = 0;
    ++rio_draws_seen.pictures;
    if (rio_draws_named > 0 && rio_draws_named < 500) rio_draws_named = 0;
    for (rio_order::Order& o : RioOrders()) { if (rio_order_mode >= 2) o.Picture(); o.NewPicture(); }
    if (now - checked < std::chrono::seconds(2)) return;
    checked = now;
    if (rio_order_mode >= 2) {
        int k = 0;
        for (rio_order::Order& o : RioOrders()) {
            if (o.lists > 0) ARMBAT_LOG_INFO("RioOrder", "list %d, %d times: places changed %d times in the game, %d as drawn; see-through things nearer than 100 m %d in %d runs, further %d in %d runs", k, o.lists, o.flips, o.after, o.near_things / o.lists, o.near_runs / o.lists, o.far_things / o.lists, o.far_runs / o.lists);
            for (const auto& c : o.changed) {
                const auto word = [](std::uint32_t at) { std::uint32_t v = 0; if (at != 0 && rio_order_memory != nullptr) std::memcpy(&v, rio_order_memory + at, 4); return v; };
                ARMBAT_LOG_INFO("RioOrder", "changed: %x/%x kind %x mat %x prio %d %.4f m (before %.4f) with %x/%x kind %x mat %x prio %d %.4f m (before %.4f)", c.first.node, c.first.part, word(c.first.node), c.first.material, c.first.priority, std::sqrt(c.first.distance) / 100, std::sqrt(c.first_before) / 100,
                                c.second.node, c.second.part, word(c.second.node), c.second.material, c.second.priority, std::sqrt(c.second.distance) / 100, std::sqrt(c.second_before) / 100);
            }
            if (o.twice > 0) ARMBAT_LOG_INFO("RioOrder", "the same thing twice in a list: %d times", o.twice);
            o.changed.clear(); o.twice = 0;
            o.pictures = o.close = o.flips = o.after = o.lists = o.near_things = o.near_runs = o.far_things = o.far_runs = 0; ++k;
        }
        RioDrawCounts& d = rio_draws_seen;
        ARMBAT_LOG_INFO("RioOrder", "draws a picture: %d, of them cars %d, city from its buffer %d, gathered %d", d.all / d.pictures, d.cars / d.pictures, d.city / d.pictures, d.gathered / d.pictures);
    }
    rio_draws_seen = {};
    static int round = 0;
    if (rio_order_mode >= 2 && ++round % 5 == 0) rio_draws_named = 500;
    int mode = 1;
    if (std::FILE* f = std::fopen(RioFile("rio_order").c_str(), "r")) { if (std::fscanf(f, "%d", &mode) != 1) mode = 1; std::fclose(f); }
    rio_order_mode = mode;
    float bands = 30;                               // files/rio_bands: metres, 100 = as before
    if (std::FILE* f = std::fopen(RioFile("rio_bands").c_str(), "r")) { if (std::fscanf(f, "%f", &bands) != 1) bands = 30; std::fclose(f); }
    Dynarmic::A32::revival_bands = bands;
    Dynarmic::A32::revival_order = mode == 0 ? nullptr : +[](unsigned char* memory, unsigned int list, unsigned int count) {
        rio_order_memory = memory;
        auto* const entries = reinterpret_cast<rio_order::Entry*>(memory + list);
        rio_order::Order& o = RioOrders()[std::min(rio_order_list++, 3)];
        if (rio_order_mode >= 2) o.Count(entries, count);
        if (rio_order_mode <= 2) o.Steady(entries, count);
        if (rio_order_mode >= 2) { o.CountAfter(entries, count); o.Runs(entries, count); }
    };
}
// The city's file (2.1 GB) read into the memory nobody uses, slowly and behind everything else. Textures and models are read while driving, on the game's own thread, and a read that had to go to the
// storage took 10 to 16 ms ("game stutters", issue 10 of 31 Dec). The system gives this memory away at once when anybody needs it. files/rio_ahead 0 = off.
void RioReadAhead(const std::string& path) {
    if (std::FILE* f = std::fopen(RioFile("rio_ahead").c_str(), "r")) { int on = 1; if (std::fscanf(f, "%d", &on) != 1) on = 1; std::fclose(f); if (on == 0) return; }
    std::thread([path] {
        ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 19);
        ::syscall(SYS_ioprio_set, 1, 0, 3 << 13);                 // the storage only when nobody else wants it
        std::this_thread::sleep_for(std::chrono::seconds(20));     // the start has the storage for itself
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        constexpr std::size_t kPiece = std::size_t{1} << 20;
        std::vector<char> piece(kPiece);
        off_t at = 0; const char* why = "all of it";
        for (int n = 0;; ++n) {
            if (n % 32 == 0) {
                long free_kb = 0; char line[160];
                if (std::FILE* f = std::fopen("/proc/meminfo", "r")) { while (std::fgets(line, sizeof(line), f)) if (std::sscanf(line, "MemAvailable: %ld", &free_kb) == 1) break; std::fclose(f); }
                if (free_kb < 2500000) { why = "no more memory to spare"; break; }
            }
            const auto before = std::chrono::steady_clock::now();
            const ssize_t got = ::pread(fd, piece.data(), kPiece, at);
            if (got <= 0) break;
            at += got;
            const auto took = std::chrono::steady_clock::now() - before;
            std::this_thread::sleep_for(took > std::chrono::milliseconds(1) ? std::max<std::chrono::steady_clock::duration>(took * 3, std::chrono::milliseconds(10)) : std::chrono::steady_clock::duration(std::chrono::milliseconds(2)));
        }
        ::close(fd);
        ARMBAT_LOG_INFO("RioAhead", "%lld MB of the city read ahead: %s", static_cast<long long>(at >> 20), why);
    }).detach();
}
/** The game is about to open a file: its expansion file gets the trees in one piece first (rio_trees.h). files/rio_trees 0 = as in the original, from the next start on. */
void RioCityFile(const std::string& path) {
    if (path.size() < 5 || path.compare(path.size() - 4, 4, ".obb") != 0 || path.find("/main.12030.") == std::string::npos || ::access(path.c_str(), R_OK) != 0) return;     // the game asks for it at places where it is not, too
    static std::once_flag once;
    std::call_once(once, [&path] {
        int on = 1;
        if (std::FILE* f = std::fopen(RioFile("rio_trees").c_str(), "r")) { if (std::fscanf(f, "%d", &on) != 1) on = 1; std::fclose(f); }
        const std::string said = rio_trees::Prepare(path, RioFile("rio_trees.old"), RioFile("rio_trees.done"), on != 0);
        ARMBAT_LOG_INFO("RioTrees", "%s", said.empty() ? (on != 0 ? "in one piece already" : "as in the original") : said.c_str());
        RioReadAhead(path);
    });
}
void RioSecondBegin() { if (rio_second != nullptr) rio_second->Begin(g_rio_pictures.load(std::memory_order_relaxed)); }     // the game begins to choose what is seen
void RioWallsFrame() {                                            // files/rio_hidden: 0 = everything is drawn
    static bool read = false, there = false;
    static std::chrono::steady_clock::time_point checked{};
    static int pictures = 0;
    ++pictures;
    RioWalls().Next();
    const auto now = std::chrono::steady_clock::now();
    if (read && now - checked < std::chrono::seconds(2)) return;
    checked = now;
    RioCores();
    { int second = 0; if (std::FILE* f = std::fopen(RioFile("rio_second").c_str(), "r")) { if (std::fscanf(f, "%d", &second) != 1) second = 0; std::fclose(f); } rio_second_mode.store(second, std::memory_order_relaxed); }
    rio_walls::Walls& w = RioWalls();
    if (!read) { read = true; there = w.Read(RioFile("rio_walls.bin").c_str()); ARMBAT_LOG_INFO("RioWalls", "%zu walls", w.tri.size()); }
    if (!there) return;
    int on = 1;
    if (std::FILE* f = std::fopen(RioFile("rio_hidden").c_str(), "r")) { if (std::fscanf(f, "%d", &on) != 1) on = 1; std::fclose(f); }
    float tiny = 0;
    if (std::FILE* f = std::fopen(RioFile("rio_tiny").c_str(), "r")) { if (std::fscanf(f, "%f", &tiny) != 1) tiny = 0; std::fclose(f); }
    w.tiny = std::clamp(tiny, 0.0f, 60.0f);
    w.reach = on > 1 ? static_cast<float>(std::clamp(on, 50, 800)) * 100 : 30000;
    Dynarmic::A32::revival_hidden = on != 0 ? +[](const unsigned char* frustum, const float* box) { RioSecondBegin(); return RioWalls().Hidden(frustum, box); } : nullptr;
    static int turn = 0;
    if (++turn % 5 == 0 && pictures > 0) ARMBAT_LOG_INFO("RioWalls", "a picture: %d pieces, %d behind walls, %d too small, %d walls drawn, %.2f ms", w.asked / pictures, w.left_out / pictures, w.too_small / pictures, w.drawn, w.spent * 1000 / pictures);
    if (static int told = 0; w.looks > 0 && told < 3 && turn % 5 == 0) {
        ++told; const float* f = w.seen_from;
        ARMBAT_LOG_INFO("RioWalls", "camera %.0f %.0f %.0f, view %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.1f %.1f %.1f %.3f", f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15], f[16], f[17], f[18]);
        ARMBAT_LOG_INFO("RioWalls", "lens %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f | %.3f %.3f %.3f %.3f, %d looks", f[19], f[20], f[21], f[22], f[23], f[24], f[25], f[26], f[27], f[28], f[29], f[30], f[31], f[32], f[33], f[34], w.looks);
    }
    if (turn % 5 == 0) { w.asked = w.left_out = w.too_small = pictures = 0; w.spent = 0; }
}
void RioLightForget(unsigned int target, int level) {             // the game itself loads something into the texture that is bound
    if (target != 0x0de1 || level != 0 || !RioLights().Any()) return;
    static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    int bound = 0;
    get(0x8069, &bound);
    RioLights().Forget(static_cast<unsigned int>(bound));
}

// ---- revival: shadows in the shape of who throws them ----------------------
// The game library draws people and vehicles near him a second time, laid flat on the ground (tools/squad/squad.c, lay()), between two calls of
// glPixelStorei 0x5249000f. Whatever colours that would give, only this much light is left where it falls; the stencil keeps overlapping parts from
// darkening twice.
bool rio_flat_on = false;                                        // people: their corners come in the place of the world, so the matrix of the draw is changed
float rio_flat[16];
bool rio_state_known = false;                                    // what the driver answered about blending, depth and stencil still holds: the game has changed nothing since
bool rio_mask = false;                                           // he himself, drawn into the stencil alone: nothing darkens him, so his shadow may be drawn a hand above the ground
float rio_shade_much = 1;                                        // how dark the shadows of people and vehicles are, from the menu
int rio_shade = 0;                                               // thousandths of the light that is left; 0 = normal drawing
float RioGrey();                                                 // rio_weather.inc: 0 = sun, 1 = no sun to throw a shadow
bool rio_shade_night = false;                                    // lamps, no blue sky: the shadow has no tint
void RioShade(int left) {
    rio_shade_night = left > 2000;
    if (left > 2000) left -= 2000;
    if (left > 0) left = std::clamp(1000 - static_cast<int>(static_cast<float>(1000 - left) * rio_shade_much * (1 - 0.50f * RioGrey())), 200, 999);   // under clouds half as dark, still his own shape: no round blob any more (his pictures, 28 Dec 18:27)
    static bool said = false;
    static const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
    if (left > 0 && rio_shade == 0) {
        int bits = 0;
        get(0x0d57, &bits);
        if (!said) { said = true; ARMBAT_LOG_INFO("RioShade", "stencil bits %d", bits); }
        static const auto clear = Gl<void (*)(unsigned int)>("glClear");
        static const auto value = Gl<void (*)(int)>("glClearStencil");
        static const auto mask = Gl<void (*)(unsigned int)>("glStencilMask");
        int before = 0;
        get(0x0b98, &before);
        mask(0xff); value(0); clear(0x0400); mask(static_cast<unsigned int>(before));
    }
    if (rio_shade == 0) rio_state_known = false;
    rio_shade = left;
}
class RioShadeDraw {
public:
    RioShadeDraw() : on_(rio_shade > 0) {
        if (!on_) return;
        const Api& gl = Functions();
        if (!rio_state_known) {                                  // about 25 questions; asked at every draw they made the shadows dear on slow drivers
            for (int i = 0; i < 6; ++i) was_[i] = gl.is(kCaps[i]) != 0;
            gl.get(0x80c9, &blend_[0]); gl.get(0x80c8, &blend_[1]); gl.get(0x80cb, &blend_[2]); gl.get(0x80ca, &blend_[3]);
            gl.get(0x8009, &equation_[0]); gl.get(0x883d, &equation_[1]);
            gl.bools(0x0b72, &depth_); gl.get(0x0b74, &func_);
            gl.get(0x0b92, &stencil_[0]); gl.get(0x0b97, &stencil_[1]); gl.get(0x0b93, &stencil_[2]); gl.get(0x0b94, &op_[0]); gl.get(0x0b95, &op_[1]); gl.get(0x0b96, &op_[2]);
            gl.floats(0x8005, colour_); gl.floats(0x8038, &offset_[0]); gl.floats(0x2a00, &offset_[1]);
            rio_state_known = true;
        }
        if (rio_mask) {
            gl.enable(0x0b71); gl.enable(0x0b90); gl.disable(0x0be2);
            gl.colormask(0, 0, 0, 0); gl.depthmask(0); gl.depthfunc(0x0203); gl.polygonoffset(-1.0f, -4.0f); gl.enable(0x8037);
            gl.stencilfunc(0x0207, 1, 0xff); gl.stencilop(0x1e00, 0x1e00, 0x1e01);
            return;
        }
        const float k = static_cast<float>(rio_shade) / 1000.0f;
        gl.enable(0x0be2); gl.enable(0x0b71); gl.enable(0x8037); gl.enable(0x0b90); gl.disable(0x0b44);
        gl.blendfunc(0, 0x8001, 0, 1); gl.blendequation(0x8006, 0x8006); rio_shade_night ? gl.blendcolor(k, k, k, 1.0f) : gl.blendcolor(k * 0.96f, k * 0.98f, std::min(k * 1.06f, 1.0f), 1.0f);
        gl.depthmask(0); gl.depthfunc(0x0203); gl.polygonoffset(rio_flat_on ? -1.5f : -4.0f, rio_flat_on ? -6.0f : -24.0f);          // cars: the road that is seen is not always the one they stand on
        if (rio_flat_on) Lay(gl);
        gl.stencilfunc(0x0202, 0, 0xff); gl.stencilop(0x1e00, 0x1e00, 0x1e02);
    }
    ~RioShadeDraw() {
        if (!on_) return;
        const Api& gl = Functions();
        if (rio_mask) gl.colormask(1, 1, 1, 1);
        if (place_ >= 0) gl.matrix(place_, 1, 0, before_);
        for (int i = 0; i < 6; ++i) (was_[i] ? gl.enable : gl.disable)(kCaps[i]);
        gl.blendfunc(blend_[0], blend_[1], blend_[2], blend_[3]); gl.blendequation(equation_[0], equation_[1]);
        gl.blendcolor(colour_[0], colour_[1], colour_[2], colour_[3]);
        gl.depthmask(depth_); gl.depthfunc(func_); gl.polygonoffset(offset_[0], offset_[1]);
        gl.stencilfunc(stencil_[0], stencil_[1], stencil_[2]); gl.stencilop(op_[0], op_[1], op_[2]);
    }
    RioShadeDraw(const RioShadeDraw&) = delete;
    RioShadeDraw& operator=(const RioShadeDraw&) = delete;

private:
    using Cap = void (*)(unsigned int);
    static constexpr unsigned int kCaps[6] = {0x0be2, 0x0b71, 0x8037, 0x0b90, 0x0b44, 0x0c11};
    struct Api;
    void Lay(const Api& gl) {                                     // picture = matrix x flat x corner
        int program = 0;
        gl.get(0x8b8d, &program);
        if (program == 0) return;
        place_ = gl.where(static_cast<unsigned int>(program), "WorldViewProjectionMatrix");
        if (place_ < 0) place_ = gl.where(static_cast<unsigned int>(program), "matWorldViewProjection");
        if (place_ < 0) return;
        gl.read(static_cast<unsigned int>(program), place_, before_);
        // his own: the corners go 14 cm towards the eye, in depth only (the same dot of the screen), for roads that are seen above the one he stands on
        const float feet[3] = {rio_flat[3], rio_flat[7], rio_flat[11]};
        float flat[16];
        std::memcpy(flat, rio_flat, 64);
        flat[3] = flat[7] = flat[11] = 0;                          // the bottom row carries his feet
        float now[16];
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r) {
                float v = 0;
                for (int k = 0; k < 4; ++k) v += before_[4 * k + r] * flat[4 * c + k];
                now[4 * c + r] = v;
            }
        if (feet[0] != 0 || feet[1] != 0) {
            const float* m = before_;
            const float ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
            const float away = m[3] * feet[0] + m[7] * feet[1] + m[11] * feet[2] + m[15];
            if (ww > 1e-12f && away > 60) {
                const float a = (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww, b = m[14] - a * m[15];
                now[14] += b * (14.0f / (away - 14.0f));
            }
        }
        gl.matrix(place_, 1, 0, now);
    }
    struct Api {
        std::add_const_t<void (*)(int, int, unsigned char, const float*)> matrix = Gl<void (*)(int, int, unsigned char, const float*)>("glUniformMatrix4fv");
        std::add_const_t<void (*)(unsigned int, int, float*)> read = Gl<void (*)(unsigned int, int, float*)>("glGetUniformfv");
        std::add_const_t<int (*)(unsigned int, const char*)> where = Gl<int (*)(unsigned int, const char*)>("glGetUniformLocation");
        std::add_const_t<unsigned char (*)(unsigned int)> is = Gl<unsigned char (*)(unsigned int)>("glIsEnabled");
        std::add_const_t<void (*)(unsigned int, int*)> get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
        std::add_const_t<void (*)(unsigned int, unsigned char*)> bools = Gl<void (*)(unsigned int, unsigned char*)>("glGetBooleanv");
        std::add_const_t<void (*)(unsigned int, float*)> floats = Gl<void (*)(unsigned int, float*)>("glGetFloatv");
        const Cap enable = Gl<Cap>("glEnable");
        const Cap disable = Gl<Cap>("glDisable");
        std::add_const_t<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)> blendfunc = Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>("glBlendFuncSeparate");
        std::add_const_t<void (*)(unsigned int, unsigned int)> blendequation = Gl<void (*)(unsigned int, unsigned int)>("glBlendEquationSeparate");
        std::add_const_t<void (*)(float, float, float, float)> blendcolor = Gl<void (*)(float, float, float, float)>("glBlendColor");
        std::add_const_t<void (*)(unsigned char)> depthmask = Gl<void (*)(unsigned char)>("glDepthMask");
        std::add_const_t<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)> colormask = Gl<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)>("glColorMask");
        std::add_const_t<void (*)(unsigned int)> depthfunc = Gl<void (*)(unsigned int)>("glDepthFunc");
        std::add_const_t<void (*)(float, float)> polygonoffset = Gl<void (*)(float, float)>("glPolygonOffset");
        std::add_const_t<void (*)(unsigned int, int, unsigned int)> stencilfunc = Gl<void (*)(unsigned int, int, unsigned int)>("glStencilFunc");
        std::add_const_t<void (*)(unsigned int, unsigned int, unsigned int)> stencilop = Gl<void (*)(unsigned int, unsigned int, unsigned int)>("glStencilOp");
    };
    static const Api& Functions() { static const Api api; return api; }      // looked up at the first use, when the graphics library is there
    bool on_;
    static inline bool was_[6] = {};
    int place_ = -1;
    float before_[16] = {};
    static inline int blend_[4] = {}, equation_[2] = {}, func_ = 0, stencil_[3] = {}, op_[3] = {};
    static inline unsigned char depth_ = 1;
    static inline float colour_[4] = {}, offset_[2] = {};
};

// Test help: while files/rio_watch exists, the car or boat the player sits in is written down every fifth frame.
void RioWatch(HleCall& call, std::uint32_t vehicle) {
    static int frame = 0;
    static bool on = false;
    if (frame++ % 300 == 0) {
        std::FILE* f = std::fopen(RioFile("rio_watch").c_str(), "r");
        on = f != nullptr;
        if (f != nullptr) std::fclose(f);
    }
    if (!on || vehicle == 0 || frame % 5 != 0) return;
    const std::byte* v = call.Mapped(vehicle, 0x860);
    if (v == nullptr) return;
    const auto word = [](const std::byte* p, int o) { std::uint32_t x; std::memcpy(&x, p + o, 4); return x; };
    const auto real = [](const std::byte* p, int o) { float x; std::memcpy(&x, p + o, 4); return static_cast<double>(x); };
    const std::byte* b = word(v, 0x184) != 0 ? call.Mapped(word(v, 0x184), 0xa0) : nullptr;
    const std::byte* w = word(v, 0x2e0) != 0 ? call.Mapped(word(v, 0x2e0), 320) : nullptr;
    if (b == nullptr || w == nullptr) return;
    ARMBAT_LOG_INFO("RioWatch", "t=%lld speed=%.2f hit=%u flags=%x hand=%u gas=%.2f brake=%.2f steer=%.1f v=%.2f,%.2f w=%.3f damp=%.2f,%.2f z=%.1f,%.1f,%.1f,%.1f g=%.1f,%.1f down=%u%u%u%u",
        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() % 10000000),
        real(v, 0x98), static_cast<unsigned>(v[0xfc]), word(v, 0x518), static_cast<unsigned>(v[0x54e]), real(v, 0x510), real(v, 0x514), real(v, 0x198), real(b, 84), real(b, 88), real(b, 92),
        real(b, 0x98), real(b, 0x9c), real(w, 20), real(w, 100), real(w, 180), real(w, 260), real(w, 36), real(w, 196),
        static_cast<unsigned>(w[0x34]), static_cast<unsigned>(w[0x84]), static_cast<unsigned>(w[0xd4]), static_cast<unsigned>(w[0x124]));
}

// ---- revival: the mod menu -------------------------------------------------
// Switches and one command a frame from the app's menu to the game, and back
// what the game is doing (glPixelStorei 0x52490009, struct M of tools/mod/mod.c).
struct RioMenuCommand {
    std::uint32_t id = 0;
    float a = 0, b = 0, c = 0;
    char name[44] = {};
};
struct RioMenuState {
    std::uint32_t on = 0;
    float run = 1, slow = 1, clock = 1;
    float move[3] = {}, look[2] = {};   // free camera: cm and degrees a second
};
std::mutex rio_menu_mutex;
std::deque<RioMenuCommand> rio_menu_queue;
RioMenuState rio_menu;
std::uint32_t rio_menu_info[12] = {};
void RioMenuCommandAdd(int id, float a, float b, float c, const char* name) {
    RioMenuCommand command;
    command.id = static_cast<std::uint32_t>(id);
    command.a = a; command.b = b; command.c = c;
    if (name != nullptr) std::strncpy(command.name, name, sizeof(command.name) - 1);
    const std::lock_guard lock(rio_menu_mutex);
    if (rio_menu_queue.size() < 16) rio_menu_queue.push_back(command);
}
void RioMenuSet(std::uint32_t on, const float* v) {
    const std::lock_guard lock(rio_menu_mutex);
    rio_menu.on = on; rio_menu.run = v[0]; rio_menu.slow = v[1]; rio_menu.clock = v[2];
    std::memcpy(rio_menu.move, v + 3, sizeof(rio_menu.move));
    std::memcpy(rio_menu.look, v + 6, sizeof(rio_menu.look));
}
void RioMenuInfo(std::uint32_t* out) {
    const std::lock_guard lock(rio_menu_mutex);
    std::memcpy(out, rio_menu_info, sizeof(rio_menu_info));
}
// Test scripts give their commands in files/rio_do instead of tapping through the menu: lines "id a b c name",
// or "on bits" for the switches (added to the menu's own; "on 0" takes them back). Read twice a second and removed.
std::atomic<std::uint32_t> rio_do_on{0};
float rio_do_cam[5] = {};
std::chrono::steady_clock::time_point rio_pad_until{};
void RioPadTest(const float* at) {                               // once a picture: ends the scripted stick, and says how fast he moves
    static std::chrono::steady_clock::time_point last{};
    static float from[2];
    if (rio_pad_until == std::chrono::steady_clock::time_point{}) return;
    const auto now = std::chrono::steady_clock::now();
    if (now > rio_pad_until + std::chrono::seconds(1)) { rio_pad_until = {}; return; }
    if (now > rio_pad_until && rio_pad.on != 0) RioPad(false, 0, 0, 0, 0, 0, 0, 0);
    const float dt = std::chrono::duration<float>(now - last).count();
    if (dt < 0.1f) return;
    if (dt < 0.5f) ARMBAT_LOG_INFO("RioPace", "%.2f m/s left %.1f s", static_cast<double>(std::hypot(at[0] - from[0], at[1] - from[1]) * 0.01f / dt), static_cast<double>(std::chrono::duration<float>(rio_pad_until - now).count()));
    last = now; from[0] = at[0]; from[1] = at[1];
}
void RioDoFile() {
    static auto checked = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - checked < std::chrono::milliseconds(500)) return;
    checked = now;
    static const std::string path = [] {
        std::string p = RioClockPath();
        return p.replace(p.rfind('/') + 1, std::string::npos, "rio_do");
    }();
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (f == nullptr) return;
    char line[160];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        unsigned bits = 0;
        int id = 0;
        float a = 0, b = 0, c = 0;
        char name[44] = {};
        float v[5] = {};
        if (std::sscanf(line, "on %u", &bits) == 1) rio_do_on = bits;
        else if (std::sscanf(line, "cam %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4) == 5) { const std::lock_guard lock(rio_menu_mutex); std::memcpy(rio_do_cam, v, sizeof(v)); }   // ahead, aside, up (cm/s), turn, tilt (degrees/s), while "on 256"
        else if (std::sscanf(line, "pad %f %f %u %f", v, v + 1, &bits, v + 2) == 4) {               // left stick, buttons (tools/pad: 1 = sprint), for so many seconds; his speed goes to the log
            RioPad(true, v[0], v[1], 0, 0, 0, 0, bits);
            rio_pad_until = now + std::chrono::milliseconds(static_cast<int>(v[2] * 1000.0f));
        }
        else if (std::sscanf(line, "%d %f %f %f %43[^\n]", &id, &a, &b, &c, name) >= 1 && id > 0) RioMenuCommandAdd(id, a, b, c, name);
    }
    std::fclose(f);
    std::remove(path.c_str());
}
void RioMenuFrame(std::byte* raw) {
    RioDoFile();
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.05f);
    last = now;
    const std::lock_guard lock(rio_menu_mutex);
    std::memcpy(rio_menu_info, raw + 96, sizeof(rio_menu_info));
    const std::uint32_t seated = rio_menu_info[8] >> 8;   // guards who sit in a vehicle, for the log only
    rio_menu_info[8] &= 255;
    static auto crowd = now;                        // how full the streets are, for the log
    if (rio_menu_info[0] != 0 && now - crowd > std::chrono::seconds(2)) {
        crowd = now;
        const std::uint32_t c = rio_menu_info[11];
        ARMBAT_LOG_INFO("RioCrowd", "people=%u far=%u vehicles=%u driving=%u guards=%u seated=%u at=%.0f,%.0f,%.0f speed=%.1f", c & 255, c >> 8 & 255, c >> 16 & 255, c >> 24, rio_menu_info[8], seated,
            static_cast<double>(std::bit_cast<float>(rio_menu_info[2])), static_cast<double>(std::bit_cast<float>(rio_menu_info[3])), static_cast<double>(std::bit_cast<float>(rio_menu_info[4])), static_cast<double>(std::bit_cast<float>(rio_menu_info[6])));
    }
    RioMenuCommand command;
    // At the title screen commands are thrown away, not kept for later.
    if (rio_menu_info[0] == 0) rio_menu_queue.clear();
    if (!rio_menu_queue.empty()) {
        command = rio_menu_queue.front();
        rio_menu_queue.pop_front();
        ARMBAT_LOG_INFO("RioMenu", "command %u %g %g %g %s", command.id, command.a, command.b,
                        command.c, command.name);
    }
    static_assert(sizeof(RioMenuCommand) == 60);
    std::memcpy(raw, &command, sizeof(command));
    RioMenuState state = rio_menu;
    state.on |= rio_do_on.load(std::memory_order_relaxed);
    for (int i = 0; i < 5; ++i) (i < 3 ? state.move[i] : state.look[i - 3]) += rio_do_cam[i];
    for (float& v : state.move) v *= dt;
    for (float& v : state.look) v *= dt;
    static_assert(sizeof(RioMenuState) == 36);
    std::memcpy(raw + 60, &state, sizeof(state));
}

// ---- revival: force field and ring of fire ---------------------------------
// Drawn here, behind the world and under the buttons (glPixelStorei 0x5249000b from field() in tools/mod/mod.c, 160 bytes: what, middle, radius, camera,
// view and projection matrix). No depth test: he stands in the middle of it and the camera is outside; what would be under his feet is left out.
// Every GL state it touches is put back, because the engine remembers what it set.
void RioField(const std::byte* raw) {
    struct { std::uint32_t on; float at[3], r, cam[3], view[16], proj[16]; } d;
    static_assert(sizeof(d) == 160);
    std::memcpy(&d, raw, sizeof(d));
    static const auto get = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
    static const auto is = Gl<unsigned char (*)(unsigned)>("glIsEnabled");
    static const auto enable = Gl<void (*)(unsigned)>("glEnable");
    static const auto disable = Gl<void (*)(unsigned)>("glDisable");
    static const auto use = Gl<void (*)(unsigned)>("glUseProgram");
    static const auto create = Gl<unsigned (*)(unsigned)>("glCreateShader");
    static const auto source = Gl<void (*)(unsigned, int, const char* const*, const int*)>("glShaderSource");
    static const auto compile = Gl<void (*)(unsigned)>("glCompileShader");
    static const auto program = Gl<unsigned (*)()>("glCreateProgram");
    static const auto attach = Gl<void (*)(unsigned, unsigned)>("glAttachShader");
    static const auto bind_name = Gl<void (*)(unsigned, unsigned, const char*)>("glBindAttribLocation");
    static const auto link = Gl<void (*)(unsigned)>("glLinkProgram");
    static const auto linked = Gl<void (*)(unsigned, unsigned, int*)>("glGetProgramiv");
    static const auto place = Gl<int (*)(unsigned, const char*)>("glGetUniformLocation");
    static const auto matrix = Gl<void (*)(int, int, unsigned char, const float*)>("glUniformMatrix4fv");
    static const auto vec4 = Gl<void (*)(int, float, float, float, float)>("glUniform4f");
    static const auto bind = Gl<void (*)(unsigned, unsigned)>("glBindBuffer");
    static const auto on_attr = Gl<void (*)(unsigned)>("glEnableVertexAttribArray");
    static const auto off_attr = Gl<void (*)(unsigned)>("glDisableVertexAttribArray");
    static const auto attr = Gl<void (*)(unsigned, int, unsigned, unsigned char, int, const void*)>("glVertexAttribPointer");
    static const auto attr_is = Gl<void (*)(unsigned, unsigned, int*)>("glGetVertexAttribiv");
    static const auto attr_at = Gl<void (*)(unsigned, unsigned, void**)>("glGetVertexAttribPointerv");
    static const auto blend = Gl<void (*)(unsigned, unsigned, unsigned, unsigned)>("glBlendFuncSeparate");
    static const auto draw = Gl<void (*)(unsigned, int, int)>("glDrawArrays");
    static const auto depth_write = Gl<void (*)(unsigned char)>("glDepthMask");
    if (get == nullptr || attr_is == nullptr || blend == nullptr || draw == nullptr) return;
    int was_program = 0;
    get(0x8B8D, &was_program);
    static unsigned prog = 0;
    static int u_view, u_proj, u_at, u_eye;
    static bool bad = false;
    static std::vector<float> ball, ring;
    if (bad) return;
    if (prog == 0) {
        static const char* const vs = R"(attribute vec3 p; uniform mat4 V, P; uniform vec4 at, eye; varying vec3 n, w; varying float up;
void main(){ n = p; vec3 q = at.xyz + p * at.w; if (eye.w > 150000.0) { q = at.xyz + vec3(p.xy * at.w, p.z * 150.0 - 80.0); } w = q; up = p.z; gl_Position = P * (V * vec4(q, 1.0)); })";
        static const char* const fs = R"(precision highp float; uniform vec4 at, eye; varying vec3 n, w; varying float up;
float hash(vec2 x){ return fract(sin(dot(x, vec2(12.99, 78.23))) * 43758.5); }
float noise(vec2 x){ vec2 i = floor(x), f = fract(x); f = f * f * (3.0 - 2.0 * f); return mix(mix(hash(i), hash(i + vec2(1, 0)), f.x), mix(hash(i + vec2(0, 1)), hash(i + vec2(1, 1)), f.x), f.y); }
void main(){
  float t = 0.0; bool fire = eye.w > 150000.0; t = fire ? eye.w - 200000.0 : eye.w;
  if (fire) {
    float a = atan(n.y, n.x) * 6.0; float f = noise(vec2(a, up * 2.5 - t * 3.5)) * 0.65 + noise(vec2(a * 2.3, up * 6.0 - t * 6.0)) * 0.35;
    float k = clamp((f - up * 0.95) * 2.2, 0.0, 1.0);
    gl_FragColor = vec4(mix(vec3(1.0, 0.25, 0.02), vec3(1.0, 0.85, 0.35), k * k) * k * 0.9, k * 0.35);
  } else {
    if (w.z < at.z - 78.0) discard;
    float e = 1.0 - abs(dot(normalize(eye.xyz - w), normalize(n)));
    float wave = 0.5 + 0.5 * sin(n.z * 26.0 - t * 5.0);
    float k = 0.10 + 0.62 * e * e * e + 0.07 * wave * e;
    gl_FragColor = vec4(vec3(0.18, 0.55, 1.0) * k, k * 0.45);
  }
})";
        const auto shader = [&](unsigned kind, const char* text) { const unsigned h = create(kind); source(h, 1, &text, nullptr); compile(h); return h; };
        prog = program();
        attach(prog, shader(0x8B31, vs));
        attach(prog, shader(0x8B30, fs));
        bind_name(prog, 0, "p");
        link(prog);
        int ok = 0;
        linked(prog, 0x8B82, &ok);
        ARMBAT_LOG_INFO("RioField", "shader %s; projection %.4f %.4f %.4f %.4f, camera %.0f %.0f %.0f, middle %.0f %.0f %.0f", ok ? "ready" : "FAILED", static_cast<double>(d.proj[10]), static_cast<double>(d.proj[11]),
            static_cast<double>(d.proj[14]), static_cast<double>(d.proj[15]), static_cast<double>(d.cam[0]), static_cast<double>(d.cam[1]), static_cast<double>(d.cam[2]), static_cast<double>(d.at[0]), static_cast<double>(d.at[1]), static_cast<double>(d.at[2]));
        if (!ok) { bad = true; return; }
        u_view = place(prog, "V"); u_proj = place(prog, "P"); u_at = place(prog, "at"); u_eye = place(prog, "eye");
        const auto put = [](std::vector<float>& v, float a, float b, bool flat) {      // a turn, height angle
            if (flat) { v.insert(v.end(), {std::cos(a), std::sin(a), b}); return; }
            v.insert(v.end(), {std::cos(a) * std::cos(b), std::sin(a) * std::cos(b), std::sin(b)});
        };
        constexpr float pi = 3.14159265f;
        const auto grid = [&](std::vector<float>& v, int n, int m, float lo, float hi, bool flat) {
            for (int j = 0; j < m; j++) for (int i = 0; i < n; i++) {
                const float a0 = 2 * pi * i / n, a1 = 2 * pi * (i + 1) / n, b0 = lo + (hi - lo) * j / m, b1 = lo + (hi - lo) * (j + 1) / m;
                put(v, a0, b0, flat); put(v, a1, b0, flat); put(v, a1, b1, flat); put(v, a0, b0, flat); put(v, a1, b1, flat); put(v, a0, b1, flat);
            }
        };
        grid(ball, 40, 20, -pi / 2, pi / 2, false);
        grid(ring, 40, 1, 0, 1, true);
    }
    int array = 0, src_rgb = 0, dst_rgb = 0, src_a = 0, dst_a = 0, mask = 0, a_on = 0, a_size = 0, a_type = 0, a_norm = 0, a_stride = 0, a_buffer = 0;
    void* a_ptr = nullptr;
    get(0x8894, &array); get(0x80C9, &src_rgb); get(0x80C8, &dst_rgb); get(0x80CB, &src_a); get(0x80CA, &dst_a); get(0x0B72, &mask);
    attr_is(0, 0x8622, &a_on); attr_is(0, 0x8623, &a_size); attr_is(0, 0x8625, &a_type); attr_is(0, 0x886A, &a_norm); attr_is(0, 0x8624, &a_stride); attr_is(0, 0x889F, &a_buffer);
    attr_at(0, 0x8645, &a_ptr);
    const bool b_on = is(0x0BE2) != 0, d_on = is(0x0B71) != 0, c_on = is(0x0B44) != 0, s_on = is(0x0C11) != 0, st_on = is(0x0B90) != 0;
    enable(0x0BE2); disable(0x0B71); disable(0x0B44); disable(0x0C11); disable(0x0B90);
    depth_write(0);
    blend(1, 0x0303, 0, 1);                        // ONE, ONE_MINUS_SRC_ALPHA; the picture's own alpha stays
    use(prog);
    matrix(u_view, 1, 0, d.view);
    matrix(u_proj, 1, 0, d.proj);
    bind(0x8892, 0);
    on_attr(0);
    const float t = static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() % 600000) * 0.001f;
    if ((d.on & 1u) != 0) {
        vec4(u_at, d.at[0], d.at[1], d.at[2], d.r);
        vec4(u_eye, d.cam[0], d.cam[1], d.cam[2], t);
        attr(0, 3, 0x1406, 0, 12, ball.data());
        draw(4, 0, static_cast<int>(ball.size() / 3));
    }
    if ((d.on & 2u) != 0) {
        vec4(u_eye, d.cam[0], d.cam[1], d.cam[2], 200000.0f + t);
        attr(0, 3, 0x1406, 0, 12, ring.data());
        for (int i = 0; i < 3; i++) { vec4(u_at, d.at[0], d.at[1], d.at[2], d.r * (0.42f + 0.16f * static_cast<float>(i))); draw(4, 0, static_cast<int>(ring.size() / 3)); }
    }
    bind(0x8892, static_cast<unsigned>(a_buffer));
    if (a_size >= 1 && a_size <= 4 && a_type != 0) attr(0, a_size, static_cast<unsigned>(a_type), static_cast<unsigned char>(a_norm), a_stride, a_ptr);
    if (a_on == 0) off_attr(0);
    bind(0x8892, static_cast<unsigned>(array));
    use(static_cast<unsigned>(was_program));
    blend(static_cast<unsigned>(src_rgb), static_cast<unsigned>(dst_rgb), static_cast<unsigned>(src_a), static_cast<unsigned>(dst_a));
    depth_write(static_cast<unsigned char>(mask != 0));
    if (!b_on) disable(0x0BE2);
    if (d_on) enable(0x0B71);
    if (c_on) enable(0x0B44);
    if (s_on) enable(0x0C11);
    if (st_on) enable(0x0B90);
}

// ---- revival: the game clock survives a restart ---------------------------
// The game starts every launch at 07:30 and a day takes over an hour, so night
// was never reached in short sessions. The clock is written to the app's files
// every 10 s and handed back on the first update of the next launch.
std::string RioClockPath() {
    char cmdline[256] = {};
    if (FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
        std::fread(cmdline, 1, sizeof(cmdline) - 1, f);
        std::fclose(f);
    }
    std::string package(cmdline);
    const std::size_t colon = package.find(':');
    if (colon != std::string::npos) package.resize(colon);
    return "/data/data/" + package + "/files/rio_clock";
}
std::uint32_t RioClockSaved() {
    unsigned value = 0;
    if (FILE* f = std::fopen(RioClockPath().c_str(), "rb")) {
        if (std::fscanf(f, "%u", &value) != 1) value = 0;
        std::fclose(f);
    }
    return value % 86400000u;
}
void RioClockReport(std::uint32_t time) {
    static const std::string path = RioClockPath();
    static auto written = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - written < std::chrono::seconds(10)) return;
    written = now;
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "%u\n", time % 86400000u);
        std::fclose(f);
    }
}

namespace rio_shader_cache {

struct Binary {
    unsigned int format = 0;
    std::vector<char> bytes;
};

std::mutex mutex;
std::unordered_map<unsigned int, std::string> sources;   // shader -> source
std::set<unsigned int> pending;                           // compile deferred
std::unordered_map<unsigned int, std::vector<unsigned int>> attached;
std::unordered_map<unsigned int, std::string> bindings;   // program -> attribs
std::unordered_map<std::uint64_t, Binary> binaries;
std::string directory;
bool loaded = false;
std::atomic<unsigned> hits{0};
std::atomic<unsigned> misses{0};

std::uint64_t Hash(const std::string& text, std::uint64_t h = 1469598103934665603ull) {
    for (unsigned char c : text) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return h;
}

void LoadLocked() {
    if (loaded) return;
    loaded = true;
    char cmdline[256] = {};
    if (FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
        std::fread(cmdline, 1, sizeof(cmdline) - 1, f);
        std::fclose(f);
    }
    std::string package(cmdline);
    const std::size_t colon = package.find(':');
    if (colon != std::string::npos) package.resize(colon);
    if (package.empty()) return;
    directory = "/data/data/" + package + "/cache/rio_shaders";
    mkdir(directory.c_str(), 0700);
    DIR* dir = opendir(directory.c_str());
    if (dir == nullptr) return;
    unsigned count = 0;
    while (dirent* entry = readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.size() != 20 || name.compare(16, 4, ".bin") != 0) continue;
        const std::uint64_t key = std::strtoull(name.substr(0, 16).c_str(), nullptr, 16);
        FILE* f = std::fopen((directory + "/" + name).c_str(), "rb");
        if (f == nullptr) continue;
        Binary binary;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size > 4 && size < (8 << 20) &&
            std::fread(&binary.format, 4, 1, f) == 1) {
            binary.bytes.resize(static_cast<std::size_t>(size - 4));
            if (std::fread(binary.bytes.data(), 1, binary.bytes.size(), f) == binary.bytes.size()) {
                binaries[key] = std::move(binary);
                ++count;
            }
        }
        std::fclose(f);
    }
    closedir(dir);
    ARMBAT_LOG_INFO("Armbat", "shader cache: %u programs loaded from disk", count);
}

void Store(std::uint64_t key, const Binary& binary) {
    if (directory.empty()) return;
    char name[32];
    std::snprintf(name, sizeof(name), "/%016llx.bin", static_cast<unsigned long long>(key));
    const std::string path = directory + name;
    const std::string temp = path + ".tmp";
    FILE* f = std::fopen(temp.c_str(), "wb");
    if (f == nullptr) return;
    const bool ok = std::fwrite(&binary.format, 4, 1, f) == 1 &&
        std::fwrite(binary.bytes.data(), 1, binary.bytes.size(), f) == binary.bytes.size();
    std::fclose(f);
    if (ok) std::rename(temp.c_str(), path.c_str());
    else std::remove(temp.c_str());
}

void Compile(unsigned int shader) {
    static const auto compile = Gl<void (*)(unsigned int)>("glCompileShader");
    if (compile != nullptr) compile(shader);
}

// Called with the mutex held: compiles every deferred shader of the program.
void CompilePendingLocked(unsigned int program) {
    auto it = attached.find(program);
    if (it == attached.end()) return;
    for (unsigned int shader : it->second) {
        if (pending.erase(shader) != 0) Compile(shader);
    }
}

bool Key(unsigned int program, std::uint64_t* key) {
    auto it = attached.find(program);
    if (it == attached.end() || it->second.empty()) return false;
    std::uint64_t h = Hash("rio-v1");
    for (unsigned int shader : it->second) {
        auto source = sources.find(shader);
        if (source == sources.end()) return false;
        h = Hash(source->second, h);
        h = Hash("|", h);
    }
    auto binding = bindings.find(program);
    if (binding != bindings.end()) h = Hash(binding->second, h);
    *key = h;
    return true;
}

// The whole link. Returns after the program is linked one way or the other.
void Link(unsigned int program, void (*link)(unsigned int)) {
    static const auto program_binary =
        Gl<void (*)(unsigned int, unsigned int, const void*, int)>("glProgramBinary");
    static const auto get_binary =
        Gl<void (*)(unsigned int, int, int*, unsigned int*, void*)>("glGetProgramBinary");
    static const auto get_program =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetProgramiv");
    static const auto parameter =
        Gl<void (*)(unsigned int, unsigned int, int)>("glProgramParameteri");
    static const auto get_error = Gl<unsigned int (*)(void)>("glGetError");
    std::lock_guard lock(mutex);
    LoadLocked();
    std::uint64_t key = 0;
    const bool keyed = Key(program, &key) && program_binary != nullptr &&
        get_binary != nullptr && get_program != nullptr;
    if (keyed) {
        auto found = binaries.find(key);
        if (found != binaries.end()) {
            program_binary(program, found->second.format, found->second.bytes.data(),
                           static_cast<int>(found->second.bytes.size()));
            int linked = 0;
            get_program(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
            if (linked != 0) {
                const unsigned n = hits.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 4 || n % 50 == 0) {
                    ARMBAT_LOG_INFO("Armbat", "shader cache: hit #%u (misses %u)", n,
                                    misses.load(std::memory_order_relaxed));
                }
                return;
            }
            // Refused: another driver build. Forget it and link for real.
            if (get_error != nullptr) {
                for (int i = 0; i < 8 && get_error() != 0; ++i) {}
            }
            binaries.erase(found);
        }
    }
    CompilePendingLocked(program);
    if (keyed && parameter != nullptr) {
        parameter(program, 0x8257 /* GL_PROGRAM_BINARY_RETRIEVABLE_HINT */, 1);
        if (get_error != nullptr) {
            for (int i = 0; i < 8 && get_error() != 0; ++i) {}
        }
    }
    link(program);
    MatchUniformPrecision(program, link);
    if (!keyed) return;
    misses.fetch_add(1, std::memory_order_relaxed);
    int linked = 0;
    get_program(program, 0x8b82 /* GL_LINK_STATUS */, &linked);
    if (linked == 0) return;
    int length = 0;
    get_program(program, 0x8741 /* GL_PROGRAM_BINARY_LENGTH */, &length);
    if (length <= 0 || length > (8 << 20)) return;
    Binary binary;
    binary.bytes.resize(static_cast<std::size_t>(length));
    int written = 0;
    get_binary(program, length, &written, &binary.format, binary.bytes.data());
    if (written <= 0) {
        if (get_error != nullptr) {
            for (int i = 0; i < 8 && get_error() != 0; ++i) {}
        }
        return;
    }
    binary.bytes.resize(static_cast<std::size_t>(written));
    Store(key, binary);
    binaries[key] = std::move(binary);
}

}  // namespace rio_shader_cache

// Revival: the sea's shader only shows its texture, so it stayed bright
// turquoise at night. It gets one more factor, the light on the sky, which the
// game sends once a frame (glPixelStorei 0x52490007, address of three floats).
// The engine never sees the new uniform: it would take it for one of its own
// material parameters. GL thread only.
#include "rio_weather.inc"
float RioGrey() { return std::min(1.0f, rio_weather::dark * 1.5f + 0.8f * rio_weather::now.fog); }

// The picture sheet with the flat light in front of the lamps (_packEtc/gloweffects.tga, 512 x 512 in blocks of 4): that part turns black, which adds nothing to the
// screen, because the headlights are worked out where they fall now (rioBeams). The glow on the lamps stays. Known by what is in it: our sheet or the game's own.
bool RioOldBeam(const unsigned char* in, std::vector<unsigned char>& out) {
    std::uint32_t h = 0x811c9dc5u;
    for (int y = 69; y < 95; ++y) for (const unsigned char *b = in + (y * 128 + 13) * 8, *e = b + 43 * 8; b < e; ++b) h = (h ^ *b) * 0x01000193u;
    const bool ours = h == 0x1aafef1eu;
    if (!ours && h != 0x401b95f7u) return false;
    static const unsigned char black[8] = {0, 0, 0, 0, 0xff, 0xff, 0, 0};
    out.assign(in, in + 131072);
    for (int y = 69; y < 95; ++y) for (int x = ours ? 13 : 0; x < 56; ++x) std::memcpy(out.data() + (y * 128 + x) * 8, black, 8);
    ARMBAT_LOG_INFO("RioBeam", "flat headlight pictures off (%s)", ours ? "ours" : "the game's");
    return true;
}

namespace rio_sea {

struct Program {
    unsigned int id = 0;
    int location = -1;
    unsigned int hidden = 0;   // index of the uniform that the engine must not see
    unsigned int stamp = 0;    // which picture's numbers it has
    bool city = false;         // streets and houses: the only shaders with a light map
};
std::vector<Program> programs;
float light[4] = {1.0f, 1.0f, 1.0f, 0.0f};   // sea r g b, lamps
constexpr const char* kLamp = "rioLamp";
constexpr const char* kMark = "rioAir";
constexpr const char* kAir = "uniform highp vec4 rioAir[43];\n#define rioLamp rioAir[3].x\n#define rioSeaLight rioAir[2]\n";

// Streets and houses: the painted night light holds lamplight (orange) and
// moonlight (blue) in one picture, and the night's darkening took both down.
// The orange part is lifted again, its weak edges most, so that a lamp lights
// the road and not a spot; windows that glow by themselves glow at night.
// Streets and pavements up close ("the resolution of the pavement could be increased as well without using AI", 28 Dec 23:07). A dot of the game's ground is 2 to 5 cm wide, so near the camera
// everything ran into each other. Within 15 m: edges in the picture are drawn harder, and level ground gets a grain of stones of 5, 1.6 and 0.6 cm (the finest strongest: with much of the coarse the paving stones drowned in it), worked out from the place in the world.
constexpr const char* kNear = R"(highp float rioStones(highp vec2 p, highp float size) {
  highp vec2 k = p / size, i = floor(k), t = k - i, m = vec2(floor(4000.0 / size + 0.5)); t = t * t * (3.0 - 2.0 * t);
  return mix(mix(rioHash(mod(i, m)), rioHash(mod(i + vec2(1.0, 0.0), m)), t.x), mix(rioHash(mod(i + vec2(0.0, 1.0), m)), rioHash(mod(i + 1.0, m)), t.x), t.y) - 0.5;
}
mediump float rioNear() {
  mediump float k = 1.0;
  mediump vec3 l = vec3(0.30, 0.59, 0.11);
  highp float e = 0.00044;
  mediump float here = dot(texture2D(DiffuseSampler, vTexCoord0).rgb, l), round_ = 0.25 * dot(texture2D(DiffuseSampler, vTexCoord0 + vec2(e, 0.0)).rgb + texture2D(DiffuseSampler, vTexCoord0 - vec2(e, 0.0)).rgb
      + texture2D(DiffuseSampler, vTexCoord0 + vec2(0.0, e)).rgb + texture2D(DiffuseSampler, vTexCoord0 - vec2(0.0, e)).rgb, l);
  k += clamp(1.8 * (here - round_) / max(round_, 0.08), -0.26, 0.20) * clamp(1.4 - rioD.w / 800.0, 0.0, 1.0) * rioAir[26].w;
  // Pale ground in the sun is lit past white and cut off there: stains and cracks that its picture has were gone (the path at the yacht, 29 Dec). Where that happened they come back from the picture itself.
  mediump float lost = smoothstep(0.80, 0.98, max(gl_FragColor.r, max(gl_FragColor.g, gl_FragColor.b)));
  if (lost > 0.0) {
    mediump float wide = dot(texture2D(DiffuseSampler, vTexCoord0, 5.0).rgb, l);
    k += lost * clamp(2.2 * (here / max(wide, 0.08) - 1.0), -0.55, 0.30) * clamp(3.0 - rioD.w / 500.0, 0.0, 1.0) * min(rioAir[26].w, 1.0);
  }
#ifdef RIO_WET
  highp vec3 px = dFdx(rioD.xyz), py = dFdy(rioD.xyz), n = cross(px, py);
  if (abs(n.z) > 0.45 * length(n)) {
    // dots of the picture on a metre: the paths by the sea belong to the pictures of the houses and have 9 to 23, a street some hundred. The fewer, the coarser and stronger the grain (his picture of 29 Dec)
    highp vec2 ux = dFdx(vTexCoord0), uy = dFdy(vTexCoord0);
    // by the direction that has fewer: a pavement is a narrow band in the picture of the street, sharp along and smeared across (seen 29 Dec at the yacht, the mean of both called it good)
    highp vec3 w = vec3(dot(px, px), dot(px, py), dot(py, py)) * 0.0001, u = vec3(dot(ux, ux), dot(ux, uy), dot(uy, uy)) * 4194304.0;
    highp float area = max(w.x * w.z - w.y * w.y, 0.0000001), both = max(u.x * u.z - u.y * u.y, 0.0) / area, sum = (u.x * w.z + u.z * w.x - 2.0 * u.y * w.y) / area;
    highp float dots = sqrt(2.0 * both / max(sum + sqrt(max(sum * sum - 4.0 * both, 0.0)), 0.0001));
    mediump float poor = 1.0 - smoothstep(27.0, 40.0, dots), level = step(0.82 * length(n), abs(n.z));
    highp vec2 g = rioD.xy + rioAir[8].xy;
    // a stone smaller than a dot of the screen would only shimmer
    mediump float a = clamp(1.5 - rioD.w / 1000.0, 0.0, 1.0), b = clamp(1.5 - rioD.w / 560.0, 0.0, 1.0), d = clamp(1.5 - rioD.w / 300.0, 0.0, 1.0);
    mediump float s = (0.04 + 0.24 * poor) * a * rioStones(g, 5.0);
    if (poor > 0.0) s += poor * a * (0.16 * rioStones(g + 700.0, 16.0) + 0.24 * rioStones(g + 3100.0, 2.5) * b - 0.10 * smoothstep(0.20, 0.45, rioStones(g + 1900.0, 3.2)));
    if (b > 0.0) s += 0.10 * b * rioStones(g + 1300.0, 1.6);
    if (d > 0.0) s += 0.15 * d * rioStones(g + 2100.0, 0.625);
    k *= 1.0 + s * max(level, poor) * rioAir[26].w;
  }
#endif
  return k;
}
)";

bool PatchLamps(std::string& source) {
    const std::string end = "color.rgb *= lmcolor;";
    const std::size_t at = source.find(end);
    const std::size_t main = source.find("void main()");
    if (at == std::string::npos || main == std::string::npos || main > at ||
        source.find(kLamp) != std::string::npos ||
        source.find("texture2D(LightMapSampler, vTexCoord1).rgb * lmpercentage0") ==
            std::string::npos) {
        return false;
    }
    const bool two = source.find("lmpercentage1") != std::string::npos;
    std::string add = "color.rgb *= lmcolor + ";
    add += two ? "mix(rioGlow(texture2D(LightMapSampler_alpha, vTexCoord1).rgb), "
                 "rioGlow(texture2D(LightMapSampler, vTexCoord1).rgb), "
                 "clamp(lmpercentage0.g / (lmpercentage0.g + lmpercentage1.g + 0.001), 0.0, 1.0));"
               : "rioGlow(texture2D(LightMapSampler, vTexCoord1).rgb);";
    if (two) add += "\n#ifdef CM\n\tcolor.rgb += Diffuse.rgb * NightColor * rioLamp * 0.8;\n#endif\n";
    // How much of the sun reaches this spot, out of the light picture: shade lies below 0.34, sun above 0.5 (all hours, all districts). For the shadows of posts, rioPosts.
    add += two ? "\n\trioLit = smoothstep(0.34, 0.52, lmcolor.g / max(lmpercentage0.g + lmpercentage1.g, 0.01));" : "\n\trioLit = smoothstep(0.34, 0.52, lmcolor.g / max(lmpercentage0.g, 0.01));";
    source.replace(at, end.size(), add);
    source.insert(main,
                  std::string(kAir) + "mediump float rioLit;\n"
                  "mediump vec3 rioGlow(mediump vec3 c) {\n"
                  "  mediump float w = clamp((c.r - c.b) * 3.0, 0.0, 1.0);\n"
                  "  return (sqrt(c) * 0.55 + c * 0.45) * vec3(0.95, 0.8, 0.57) * (w * (2.0 - w) * rioLamp);\n"
                  "}\n");
    return true;
}

bool PatchSea(std::string& source) {
    const std::size_t main = source.find("void main()");
    if (main == std::string::npos ||
        source.find("texture2D(Diffuse, vCoord0)") == std::string::npos ||
        source.find("FrameBufferScale") != std::string::npos) {
        return false;
    }
    // Waves: the picture of the water sways, and the same picture, larger and
    // drifting two ways across itself, gives crests, troughs and glints. Only
    // bounded movement for the picture itself: foam uses this shader too.
    for (const char* sampler : {"texture2D(Diffuse, vCoord0)", "texture2D(Diffuse_alpha, vCoord0)"}) {
        for (std::size_t at = main; (at = source.find(sampler, at)) != std::string::npos;) {
            const std::size_t length = std::strlen(sampler);
            source.replace(at + length - 8, 7, "rioUv()");
            at += length;
        }
    }
    source.replace(main, 11, std::string(kAir) + R"(highp vec2 rioUv() {
  highp float t = rioSeaLight.w;
  return vCoord0 + 0.018 * vec2(sin(vCoord0.y * 6.2832 + t * 1.1) + 0.6 * sin(vCoord0.x * 8.7 - t * 0.7),
                               sin(vCoord0.x * 5.1 + t * 0.9) + 0.6 * sin(vCoord0.y * 9.9 + t * 1.3));
}
void rioSea())");
    // The driver and the engine both hand over text that may end in a zero.
    while (!source.empty() && source.back() == '\0') source.pop_back();
    source += R"(
void main() {
  rioSea();
  highp float t = rioSeaLight.w;
  mediump float a = texture2D(Diffuse, vCoord0 * 0.37 + vec2(t * 0.020, t * 0.013)).r;
  mediump float b = texture2D(Diffuse, vec2(-vCoord0.y, vCoord0.x) * 0.61 + vec2(-t * 0.024, t * 0.017)).r;
  mediump float c = texture2D(Diffuse, vec2(vCoord0.y, vCoord0.x) * 0.09 + vec2(t * 0.006, -t * 0.004)).r;
  mediump float mean = texture2D(Diffuse, vCoord0, 9.0).r;
  // small ripples: up close only, further out their smaller copies are flat
  mediump float d = texture2D(Diffuse, vCoord0 * 5.3 + vec2(t * 0.11, t * 0.07)).r;
  mediump float e = texture2D(Diffuse, vec2(vCoord0.y, -vCoord0.x) * 8.7 + vec2(-t * 0.16, t * 0.12)).r;
  mediump float h = a + b + c + 0.9 * (d + e) - 4.8 * mean;
  mediump vec3 light = rioSeaLight.rgb;
  gl_FragColor.rgb = gl_FragColor.rgb * light * mix(vec3(0.62, 0.82, 0.90), vec3(1.0, 1.03, 1.04), clamp(0.6 + 1.0 * h, 0.0, 1.0))
      + vec3(1.0, 0.96, 0.86) * max(light, vec3(0.12, 0.14, 0.18)) * (smoothstep(0.30, 0.62, h) * 0.22);
  // rain clouds: a grey sea instead of a sunny blue one (rioAir[1].x = 1 in fine weather, 0.62 in the worst storm)
  gl_FragColor.rgb = mix(gl_FragColor.rgb, dot(gl_FragColor.rgb, vec3(0.30, 0.59, 0.11)) * vec3(0.70, 0.78, 0.82), clamp((1.0 - rioAir[1].x) * 2.2, 0.0, 0.8));
}
)";
    return true;
}

// The air between the camera and everything in the world, the light under the clouds, wet streets (rio_weather.inc). The distance comes from the vertex
// shader (gl_FragCoord is only half exact on some chips). Buttons, films and the pictures of effects keep their shaders.
bool Patch(std::string& source) {
    const std::size_t old = source.find("void main(void)");
    if (old != std::string::npos) source.replace(old, 15, "void main()");
    if (source.find("void main()") == std::string::npos) return false;
    const auto has = [&](const char* text) { return source.find(text) != std::string::npos; };
    const auto wrap = [&](const std::string& before, const std::string& after) {
        while (!source.empty() && source.back() == '\0') source.pop_back();
        source.replace(source.rfind("void main()"), 11, before + "void rioWorld()");
        source += after;
    };
    if (has("gl_Position")) {
        if (has("rioD")) return false;
        wrap(std::string(kAir) + "varying highp vec4 rioD;\n",
             "\nvoid main() {\n  rioWorld();\n  highp vec4 h = rioAir[4] * gl_Position.x + rioAir[5] * gl_Position.y + rioAir[6] * gl_Position.z + rioAir[7] * gl_Position.w;\n"
             "  rioD = vec4(h.xyz / (abs(h.w) > 0.000001 ? h.w : 1.0), gl_Position.w);\n}\n");
        return true;
    }
    const bool lamps = PatchLamps(source), sea = !lamps && PatchSea(source);
    const bool world = lamps || has("texture2D(DiffuseSampler");
    if (!world && !sea) return false;
    const bool car = has("CarSpecLUTSampler");
    if (car) {   // rioAir[8].z = polish: the sky in the paint and the sun's glint, by daylight (the reflection picture does not know the hour)
        const auto swap = [&](const char* from, const char* to) { const std::size_t at = source.find(from); if (at != std::string::npos) source.replace(at, std::strlen(from), to); };
        swap("+ reflectionColor.rgb * 0.4", "+ (reflectionColor.rgb * 0.4 + max(reflectionColor.rgb - 0.45, 0.0) * (0.5 * rioAir[8].z * clamp(dot(rioAir[0].rgb, vec3(0.5)), 0.0, 1.0)))");
        // What is painted on the bodywork (gaps between panels, vents, handles, lamps) stands out: sharper, lit from above like a real edge, and the sky in the paint breaks over it
        const std::string paint = "color = texture2D(DiffuseSampler, vCoord0);";
        if (const std::size_t at = source.find(paint); at != std::string::npos) {
            source.insert(at + paint.size(), "\n\tmediump vec2 rioBend = vec2(0.0);\n\tif (rioAir[8].z > 0.0) {\n\t\thighp vec2 e = vec2(0.0008, 0.0);\n"
                "\t\tmediump vec3 x0 = texture2D(DiffuseSampler, vCoord0 - e.xy).rgb, x1 = texture2D(DiffuseSampler, vCoord0 + e.xy).rgb, y0 = texture2D(DiffuseSampler, vCoord0 - e.yx).rgb, y1 = texture2D(DiffuseSampler, vCoord0 + e.yx).rgb;\n"
                "\t\tmediump vec3 w = vec3(0.30, 0.59, 0.11);\n\t\trioBend = vec2(dot(x1 - x0, w), dot(y1 - y0, w));\n\t\trioBend = sign(rioBend) * max(abs(rioBend) - 0.045, 0.0) * rioAir[8].z;\n"
                "\t\tcolor.rgb = clamp(color.rgb + (color.rgb - (x0 + x1 + y0 + y1) * 0.25) * (0.6 * rioAir[8].z * smoothstep(0.03, 0.12, abs(dot(x1 - x0, w)) + abs(dot(y1 - y0, w)))), 0.0, 1.0) * (1.0 + clamp(dot(rioBend, vec2(0.3, 0.7)), -0.22, 0.30));\n\t}\n");
            const std::string sky = "texture2D(ReflectionSampler, vCoord1)";
            for (std::size_t i = source.find(sky); i != std::string::npos; i = source.find(sky, i + 10)) source.replace(i, sky.size(), "rioSky(texture2D(ReflectionSampler, vCoord1 + rioBend * 0.30))");
        }
        swap("texture2D(CarSpecLUTSampler, specUV).a;", "texture2D(CarSpecLUTSampler, specUV).a * (1.0 + 0.8 * rioAir[8].z);");
    }
    std::string end = "\nvoid main() {\n  rioWorld();\n  if (rioD.w > 30.0) {\n    highp float q = rioD.w * rioAir[0].w;\n"
        "    mediump float f = rioAir[1].w * (1.0 - exp(-q * q));\n    mediump vec3 c = gl_FragColor.rgb";
    if (!sea) end += " * rioAir[1].rgb";
    end += ";\n";
    // Under a grey sky colours lose their strength, the sea's most: it is the sky's mirror
    end += std::string("    c = mix(c, vec3(dot(c, vec3(0.30, 0.59, 0.11)))") + (sea ? " * vec3(0.86, 0.96, 1.0), clamp((1.0 - rioAir[1].b) * 3.4, 0.0, 0.80));\n" : ", clamp((1.0 - rioAir[1].b) * 1.1, 0.0, 0.30));\n");
    if (lamps || car) end += "    if (rioAir[3].y > 0.01) c = rioWet(c);\n";
    else if (!sea) end += "    c *= 1.0 - 0.30 * rioAir[3].y;\n";                        // clothes, hair and leaves: soaked cloth is darker
    if (!sea) end += "#ifndef AB\n    if (rioAir[18].z > -90000.0) c *= rioShade();\n#endif\n";
    if (lamps) end += "#ifndef AB\n    if (rioAir[26].w > 0.0 && rioD.w < 1500.0) c *= rioNear();\n#endif\n";
    if (lamps) end += "#ifndef AB\n    if (rioAir[27].w > 0.0 && rioLit > 0.02 && rioD.w < 9000.0) c *= rioPosts();\n#endif\n";
    // Paint takes 35 % of it: made for dark asphalt, it turned a green car from dark to bright and back within half a second when another drove up behind it ("they just change shade", 30 Dec)
    if (!sea) end += std::string("#ifndef AB\n    if (rioAir[9].w > 0.0) c = ") + (car ? "mix(c, rioBeams(c), 0.35)" : "rioBeams(c)") + ";\n#endif\n";
    // rioAir[8].w = how rich the colours are (files/rio_look): by day more depth between light and shade, sunlight warm, shade cool, pale colours
    // stronger; at night only the colours, or the dark would swallow the streets. Done here it costs no extra pass over the picture.
    end += "    mediump float k = rioAir[8].w, day = clamp(dot(rioAir[0].rgb, vec3(0.5)), 0.0, 1.0), l = dot(c, vec3(0.30, 0.59, 0.11));\n"
           "    if (k > 0.0) {\n      mediump vec3 s = clamp(c, 0.0, 1.0);\n      c += (s * s * (3.0 - 2.0 * s) - s) * (0.42 * k * day);\n"
           "      mediump float chroma = clamp(max(s.r, max(s.g, s.b)) - min(s.r, min(s.g, s.b)), 0.0, 1.0);\n"      // asphalt, sand and white walls stay what they are (seen 23 Dec: a salmon road)
           "      c = max(mix(vec3(l), c, 1.0 + 0.30 * k * smoothstep(0.10, 0.28, chroma) * (1.0 - smoothstep(0.30, 0.62, chroma)) * (0.4 + 0.6 * day)), 0.0);\n"
           "      c *= mix(vec3(1.0), mix(vec3(0.96, 0.99, 1.05), vec3(1.03, 1.01, 0.97), clamp(l * 1.6, 0.0, 1.0)), min(k, 1.2) * day);\n"
           // Midday was too bright, the grass above all (his live test, 28 Dec 18:20): a tenth less in all, yellow greens a quarter less, whites from 66 % on softer
           "      c *= 1.0 - day * (0.10 + 0.20 * smoothstep(0.04, 0.22, min(c.r, c.g) - c.b) * smoothstep(0.0, 0.05, c.g * 1.05 - c.r));\n"
           // Sunlit sand, walls and roads ran into the top of the scale and lost their drawing (yellow and white patches at noon, 28 Dec). From 72 % on the light now bends off slowly.
           "      mediump float m = max(c.r, max(c.g, c.b));\n"
           "      if (m > 0.66) { mediump float to = 0.66 + 0.30 * (1.0 - exp(-(m - 0.66) * 2.2)); c = mix(c * (to / m), vec3(to), clamp((m - 1.0) * 0.5, 0.0, 0.3)); }\n    }\n"
           // the menu's own: brightness, contrast, strength of the colours, warmth (files/rio_look, all 1 1 1 0 = as made)
           "    c *= rioAir[17].x * vec3(1.0 + 0.10 * rioAir[17].w, 1.0, 1.0 - 0.12 * rioAir[17].w);\n"
           // Lights that are added to the picture (sun, lamps, flares) end in black, and black has to stay black: with little contrast it became grey, a pale square round the sun (issue 6, 31 Dec)
           "#ifndef AB\n    c = max((c - 0.42) * rioAir[17].y + 0.42, 0.0);\n#endif\n    c = max(mix(vec3(dot(c, vec3(0.30, 0.59, 0.11))), c, rioAir[17].z), 0.0);\n";
    end += "#ifdef AB\n    gl_FragColor.rgb = c * (1.0 - f);\n#else\n    gl_FragColor.rgb = mix(c, rioAir[0].rgb, f);\n#endif\n  }\n}\n";
    std::string before = lamps || sea ? "" : kAir;
    before += "varying highp vec4 rioD;\n";
    // The reflection picture is an evening sky: at noon the windows were brown (seen 28 Dec). It keeps its light and shade and takes the colour of the air at this hour, so evenings stay warm.
    if (car) before += "lowp vec4 rioSky(lowp vec4 s) {\n  mediump vec3 w = vec3(0.30, 0.59, 0.11), a = rioAir[0].rgb;\n  return vec4(mix(s.rgb, dot(s.rgb, w) * clamp(a / max(dot(a, w), 0.05), 0.5, 1.6), 0.85 * clamp(rioAir[8].z, 0.0, 1.0)), s.a);\n}\n";
    // Headlights that light what they fall on. The game has flat pictures of a light lying in the air in front of the lamps: they cut through the road wherever it is not as level or
    // as far below the lamps as they expect (his live test, 28 Dec: "half under the road", worst on low cars). Two cones a car, bright low down, dark above the lamps.
    if (!sea) before += R"(mediump float rioShade() {
  mediump float dark = 0.0;
  highp vec3 s = rioAir[26].xyz;
  for (int i = 0; i < 8; i++) {
    highp vec4 u = rioAir[18 + i];
    if (u.z < -90000.0) break;
    highp float up = u.z - rioD.z;
    if (up < 12.0 || up > 900.0) continue;
    highp vec2 to = u.xy - rioD.xy, q = s.xy * up - to;
    if (dot(q, q) < 26000.0) {
      q = fract(u.w) > 0.25 ? abs(vec2(q.x * 0.6157 + q.y * 0.788, q.y * 0.6157 - q.x * 0.788)) : abs(vec2(q.x * 0.8746 + q.y * 0.4848, q.y * 0.8746 - q.x * 0.4848));
      highp float d = max(q.x * 0.866 + q.y * 0.5, q.y) - 0.866 * floor(u.w), soft = 2.0 + up * 0.012;
      dark = max(dark, smoothstep(soft, -soft, d));
    }
    highp float l = length(s.xy) + 0.0001, along = dot(to, s.xy) / l;
    if (along > 0.0 && along < l * up) dark = max(dark, smoothstep(5.0, 2.0, abs(to.x * s.y - to.y * s.x) / l));
  }
  return 1.0 - dark * s.z;
}
)";
    if (lamps) before += rio_posts::kShader;
    if (!sea) before += R"(mediump vec3 rioBeams(mediump vec3 c) {
  mediump float sum = 0.0;
  for (int i = 0; i < 4; i++) {
    highp vec4 a = rioAir[9 + 2 * i], b = rioAir[10 + 2 * i];
    if (a.w <= 0.0) break;
    highp vec3 v = (rioD.xyz - a.xyz) * 0.01;
    mediump float d = dot(v, b.xyz);
    if (d > 0.45 && d < 34.0) {
      mediump float x = v.x * b.y - v.y * b.x, up = (v.z - d * b.z) / d, w = 0.30 + 0.17 * d, l = (x - b.w) / w, r = (x + b.w) / w;
      sum += a.w * (exp(-l * l) + exp(-r * r)) * smoothstep(0.09, -0.03, up) * smoothstep(-1.1, -0.28, up) / (1.0 + 0.012 * d * d) * smoothstep(34.0, 18.0, d) * smoothstep(0.45, 1.2, d);
    }
  }
  return c + (c * 3.6 + 0.035) * vec3(1.0, 0.93, 0.78) * (sum * (1.0 - 0.6 * clamp(max(c.r, max(c.g, c.b)), 0.0, 1.0)));
}
)";
    if (lamps || car) {
        // Which way a surface looks comes from its neighbours on the screen: the city's meshes do not promise a normal.
        const std::size_t version = source.find("#version"), line = version == std::string::npos ? std::string::npos : source.find('\n', version);
        source.insert(line == std::string::npos ? 0 : line + 1, "#ifdef GL_OES_standard_derivatives\n#extension GL_OES_standard_derivatives : enable\n#define RIO_WET\n#endif\n");
        before += R"(highp float rioHash(highp vec2 p) { p = fract(p * vec2(0.1231, 0.1373)); p += dot(p, p.yx + 19.19); return fract((p.x + p.y) * p.x); }
mediump vec3 rioWet(mediump vec3 c) {
#ifdef RIO_WET
  highp vec3 n = cross(dFdx(rioD.xyz), dFdy(rioD.xyz));
  mediump float up = abs(n.z) / max(length(n), 0.0000001), wet = rioAir[3].y, rain = rioAir[3].z;
  highp vec3 e = normalize(rioD.xyz);
  highp vec2 g = rioD.xy + rioAir[8].xy;
  mediump float edge = 1.0 - abs(e.z);
  // water mirrors no more light than there is where it lies: at dusk a full sky colour looked like snow
  mediump vec3 sky = rioAir[0].rgb * clamp(0.10 + 2.4 * dot(c, vec3(0.30, 0.59, 0.11)), 0.0, 1.0);
)";
        before += car ? R"(  // drops that stand on the paint, now and then a new one, and a wet shine
  mediump float near = clamp(1.0 - rioD.w / 1800.0, 0.0, 1.0);
  highp vec2 k = vec2(rioD.x + rioD.y + rioAir[8].x + rioAir[8].y, rioD.z * 1.4 + (rioD.x - rioD.y) * up) / 3.2;
  highp vec2 b = floor(k); highp float r = rioHash(b + 7.0), life = fract(rioAir[3].w * (0.15 + 0.5 * r) + r * 9.0);
  mediump float d = length(k - b - 0.5 + 0.25 * (r - 0.5)), bead = smoothstep(0.34, 0.22, d) * step(0.45, r) * (1.0 - life * life);
  mediump float pop = smoothstep(0.10, 0.0, life) * smoothstep(0.5, 0.1, d) * step(0.90, rioHash(b + floor(rioAir[3].w * 2.0))) * rain;
  c *= 1.0 - 0.10 * wet;
  c += sky * (wet * (0.10 + 0.16 * up * edge) + near * wet * bead * 0.22 * (0.4 + 0.6 * up) + near * pop * 0.8 * up);
)" : R"(  if (up > 0.80) {
    mediump float flat_ = smoothstep(0.80, 0.97, up);
    // sand, earth and grass drink the rain: darker, but no puddles and no mirror (with them the beach looked snowed over, 28 Dec). They are coloured, streets are grey
    mediump vec3 own = c / max(rioAir[1].rgb, vec3(0.05)); mediump float most = max(own.r, max(own.g, own.b));
    mediump float soak = smoothstep(0.24, 0.42, (most - min(own.r, min(own.g, own.b))) / max(most, 0.01));
    // puddles in the low places, a film of water everywhere else
    highp vec2 p = g / 400.0; highp vec2 i = floor(p), t = p - i; t = t * t * (3.0 - 2.0 * t);
    mediump float pool = mix(mix(rioHash(mod(i, 10.0)), rioHash(mod(i + vec2(1.0, 0.0), 10.0)), t.x), mix(rioHash(mod(i + vec2(0.0, 1.0), 10.0)), rioHash(mod(i + 1.0, 10.0)), t.x), t.y);
    pool = smoothstep(0.60 - 0.14 * wet, 0.74, pool) * wet * (1.0 - soak);
    mediump float rings = 0.0, near = clamp(1.0 - rioD.w / 2600.0, 0.0, 1.0);
    if (rain > 0.02 && near > 0.0) {
      for (int s = 0; s < 2; s++) {
        highp vec2 k = (s == 0 ? g : g + 1000.0) / (s == 0 ? 40.0 : 25.0); highp vec2 b = floor(k);
        highp float h = rioHash(mod(b, s == 0 ? 100.0 : 160.0) + float(s) * 31.0), a = rioAir[3].w * (1.3 + h) + h * 17.0, n1 = floor(a), life = a - n1;
        highp vec2 o = vec2(rioHash(b * 0.37 + n1), rioHash(b * 0.71 - n1)) * 0.5 + 0.25;
        mediump float d = length(k - b - o), hit = step(rioHash(b * 0.53 + n1 * 1.7), 0.15 + 0.8 * rain);
        rings += hit * (smoothstep(0.075, 0.0, abs(d - life * 0.24)) * (1.0 - life) + smoothstep(0.09, 0.0, d) * smoothstep(0.18, 0.0, life) * 1.6);
      }
    }
    c *= 1.0 - (0.44 * wet + 0.18 * pool) * flat_;
    mediump float look = edge * edge * edge;
    c = mix(c, sky * 1.04, clamp(look * (0.42 * wet * (1.0 - 0.85 * soak) + 0.45 * pool) + 0.10 * pool, 0.0, 0.85) * flat_);
    c += sky * rings * near * (0.20 + 0.22 * pool) * (1.0 - 0.7 * soak) * flat_;
  } else {
    c *= 1.0 - 0.16 * wet;
  }
)";
        before += "  return c;\n#else\n  return c * (1.0 - 0.22 * rioAir[3].y);\n#endif\n}\n";
        if (lamps) before += kNear;
    }
    wrap(before, end);
    return true;
}

Program* Find(unsigned int id) {
    for (Program& program : programs) {
        if (program.id == id) return &program;
    }
    return nullptr;
}

void Forget(unsigned int id) {
    programs.erase(std::remove_if(programs.begin(), programs.end(),
                                  [id](const Program& p) { return p.id == id; }),
                   programs.end());
}

void Linked(unsigned int id) {
    static const auto location = Gl<int (*)(unsigned int, const char*)>("glGetUniformLocation");
    static const auto get_program =
        Gl<void (*)(unsigned int, unsigned int, int*)>("glGetProgramiv");
    static const auto active =
        Gl<void (*)(unsigned int, unsigned int, int, int*, int*, unsigned int*, char*)>(
            "glGetActiveUniform");
    Forget(id);
    if (location == nullptr || get_program == nullptr || active == nullptr) return;
    Program program;
    program.id = id;
    program.location = location(id, kMark);
    program.city = location(id, "lmpercentage0") >= 0;
    if (program.location < 0) return;
    int count = 0;
    get_program(id, 0x8b86 /* GL_ACTIVE_UNIFORMS */, &count);
    for (int i = 0; i < count; ++i) {
        char name[64] = {};
        int size = 0;
        unsigned int type = 0;
        active(id, static_cast<unsigned int>(i), sizeof(name), nullptr, &size, &type, name);
        if (std::strncmp(name, kMark, std::strlen(kMark)) == 0) {
            program.hidden = static_cast<unsigned int>(i);
            programs.push_back(program);
            ARMBAT_LOG_INFO("Armbat", "weather in program %u", id);
            return;
        }
    }
}

void Used(unsigned int id) {
    if (programs.empty()) return;
    Program* program = Find(id);
    g_rio_city_now = program != nullptr && program->city;
    if (program == nullptr || program->stamp == rio_weather::stamp) return;
    program->stamp = rio_weather::stamp;
    static const auto set = Gl<void (*)(int, int, const float*)>("glUniform4fv");
    if (set == nullptr) return;
    // files/rio_sea = how fast the sea moves (a number, 0 = not at all), read every two seconds
    using Clock = std::chrono::steady_clock;
    static auto last = Clock::now();
    static auto checked = last - std::chrono::seconds(3);
    static float speed = 0.25f, t = 0, look = 1, shine = 1, own[4] = {1, 1, 1, 0};
    const auto now = Clock::now();
    if (now - checked > std::chrono::seconds(2)) {
        checked = now;
        std::string path = RioClockPath();
        path.replace(path.rfind('/') + 1, std::string::npos, "rio_sea");
        speed = 0.25f;
        if (std::FILE* f = std::fopen(path.c_str(), "r")) {
            float value = 0;
            if (std::fscanf(f, "%f", &value) == 1 && value >= 0 && value <= 4) speed = value;
            std::fclose(f);
        }
        // files/rio_look = "colours polish brightness contrast saturation warmth shadows"; the first two: 0 = as in 2011, up to 2, without the file 1 0; the rest may be missing
        path.replace(path.rfind('/') + 1, std::string::npos, "rio_look");
        look = own[0] = own[1] = own[2] = rio_shade_much = 1;
        shine = 0;                                                  // the paint of 2011, his wish of 30 Dec
        rio_weather::clean_air = 1;
        own[3] = 0;
        if (std::FILE* f = std::fopen(path.c_str(), "r")) {
            float v[8] = {1, 0, 1, 1, 1, 0, 1, 1};
            if (std::fscanf(f, "%f %f %f %f %f %f %f %f", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7) >= 2) {
                look = std::clamp(v[0], 0.0f, 2.0f), shine = std::clamp(v[1], 0.0f, 2.0f);
                for (int i = 0; i < 3; ++i) own[i] = std::clamp(v[2 + i], 0.5f, 1.6f);
                own[3] = std::clamp(v[5], -1.0f, 1.0f);
                rio_shade_much = std::clamp(v[6], 0.3f, 1.6f);
                rio_weather::clean_air = std::clamp(v[7], 0.0f, 1.0f);
            }
            std::fclose(f);
        }
        path.replace(path.rfind('/') + 1, std::string::npos, "rio_sound");
        int sound = 1;
        if (std::FILE* f = std::fopen(path.c_str(), "r")) { if (std::fscanf(f, "%d", &sound) != 1 || sound < 0 || sound > 2) sound = 1; std::fclose(f); }
        rio_sound::mode = sound;
    }
    t = std::fmod(t + std::min(std::chrono::duration<float>(now - last).count(), 0.1f) * speed, 6000.0f);
    last = now;
    rio_weather::air[11] = t;
    rio_weather::air[34] = shine;
    rio_weather::air[35] = look;
    std::copy(own, own + 4, rio_weather::air + 68);
    set(program->location, 43, rio_weather::air);
}

}  // namespace rio_sea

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

void RegisterGlesFunctions(HleRegistry& registry) {
    auto state = std::make_shared<GlesState>();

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
        } else if (name == 0x1f00 || name == 0x1f01) {  // GL_VENDOR, GL_RENDERER
            // A per-game override: engines that pick their quality profile
            // from the GPU name (Gangstar Rio's PhonePerformanceProfiles)
            // otherwise land on a 2012 low tier for every modern GPU.
            const char* override_value =
                std::getenv(name == 0x1f01 ? "ARMBAT_GL_RENDERER" : "ARMBAT_GL_VENDOR");
            if (override_value != nullptr && override_value[0] != '\0') {
                value = override_value;
            }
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
        // Per-game: answer without asking the driver (ARMBAT_SKIP_GLERROR=1).
        // On threaded drivers every glGetError waits for the driver thread to
        // drain; an engine that checks after most calls stalls each frame.
        // Errors the container itself set aside are still reported.
        static const bool skip_driver = [] {
            const char* value = std::getenv("ARMBAT_SKIP_GLERROR");
            return value != nullptr && value[0] == '1';
        }();
        if (skip_driver) {
            call.Return(state->pending_error.value.exchange(0));
            return;
        }
        if (function == nullptr) {
            call.Return(0u);
            return;
        }
        // The container's own probes take their errors aside instead of dropping
        // them, so the driver may hold nothing while the guest is still owed one.
        // GL keeps the first error, so the older of the two is the answer.
        const unsigned int fresh = function();
        if (fresh != 0) {
            unsigned int expected = 0;
            state->pending_error.value.compare_exchange_strong(expected, fresh);
        }
        call.Return(state->pending_error.value.exchange(0));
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
        rio_state_known = false;
        static const auto function = Gl<void (*)(unsigned int)>("glEnable");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDisable", [](HleCall& call) {
        rio_state_known = false;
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
        rio_state_known = false;
        static const auto function = Gl<void (*)(unsigned int)>("glDepthFunc");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glDepthMask", [](HleCall& call) {
        if (rio_dome) { rio_dome_mask = (call.Arg(0) & 255u) != 0; return; }
        rio_state_known = false;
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
        rio_state_known = false;
        static const auto function = Gl<void (*)(unsigned int, unsigned int)>("glBlendFunc");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glBlendFuncSeparate", [](HleCall& call) {
        rio_state_known = false;
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int, unsigned int)>(
                "glBlendFuncSeparate");
        if (function != nullptr) {
            function(call.Arg(0), call.Arg(1), call.Arg(2), call.Arg(3));
        }
    });
    registry.Add("glBlendEquation", [](HleCall& call) {
        rio_state_known = false;
        static const auto function = Gl<void (*)(unsigned int)>("glBlendEquation");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glBlendEquationSeparate", [](HleCall& call) {
        rio_state_known = false;
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBlendEquationSeparate");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
    });
    registry.Add("glBlendColor", [](HleCall& call) {
        rio_state_known = false;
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
        rio_state_known = false;
        static const auto function = Gl<void (*)(float, float)>("glPolygonOffset");
        if (function != nullptr) function(FloatArg(call, 0), FloatArg(call, 1));
    });
    registry.Add("glPolygonOffsetx", [](HleCall& call) {
        rio_state_known = false;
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
        if (call.Arg(0) >= 0x52490010u && call.Arg(0) <= 0x52490013u) {
            // Revival: phase of the day and how long it is, logged on change.
            static std::atomic<std::uint32_t> phase{99};
            const std::uint32_t now = call.Arg(0) & 3u;
            if (phase.exchange(now) != now) {
                static const char* const kNames[] = {"dawn", "day", "dusk", "night"};
                ARMBAT_LOG_INFO("RioClock", "%s, %.2f game hours long", kNames[now],
                                call.Arg(1) / 3600000.0);
            }
            return;
        }
        if (call.Arg(0) == 0x52490004u) {
            RioClockReport(call.Arg(1));
            return;
        }
        if (call.Arg(0) == 0x52490005u) {
            // Revival: first clock update of this launch. Put the saved game
            // time back (a 64-bit millisecond count) so a restart does not
            // throw the player back to 07:30.
            const std::uint32_t saved = RioClockSaved();
            std::byte* raw = call.Mapped(call.Arg(1), 8);
            if (saved != 0 && raw != nullptr) {
                const std::uint64_t value = saved;
                std::memcpy(raw, &value, 8);
            }
            ARMBAT_LOG_INFO("RioClock", "restore %.2f h", saved / 3600000.0);
            return;
        }
        if (call.Arg(0) == 0x52490040u) {                      // the game's Options menu asks (rio_options.h)
            std::byte* raw = call.Mapped(call.Arg(1), 256);
            if (raw != nullptr) {
                char ask[257] = {}; std::memcpy(ask, raw, 256); const std::string say = rio_options::Ask(ask);
                const std::size_t n = std::min<std::size_t>(say.size(), 255); std::memcpy(raw, say.data(), n); raw[n] = std::byte{0};
            }
            return;
        }
        if (call.Arg(0) == 0x52490009u) {
            std::byte* raw = call.Mapped(call.Arg(1), 144);
            if (raw != nullptr) RioMenuFrame(raw);
            return;
        }
        if (call.Arg(0) == 0x52490024u) {                      // the weather, for the game's own decisions: how it colours the world (three), and 1 = no sun to throw a shadow
            std::byte* raw = call.Mapped(call.Arg(1), 16);
            const float now[4] = {rio_weather::air[4], rio_weather::air[5], rio_weather::air[6], RioGrey()};
            if (raw != nullptr && now[0] > 0) std::memcpy(raw, now, sizeof(now));
            return;
        }
        if (call.Arg(0) == 0x5249000bu) {
            const std::byte* raw = call.Mapped(call.Arg(1), 160);
            if (raw == nullptr) return;
            struct { std::uint32_t on; float at[3], r, cam[3], view[16], proj[16]; } look;
            static_assert(sizeof(look) == 160);
            std::memcpy(&look, raw, sizeof(look));
            std::memcpy(rio_eye, look.cam, 12);
            rio_past_world = false;
            static const auto write_depth = Gl<void (*)(unsigned char)>("glDepthMask");
            static const auto get = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
            if ((look.on & 64u) != 0) { int is = 1; get(0x0B72, &is); rio_dome_mask = is != 0; rio_dome = true; write_depth(0); }     // the dome is drawn without a trace in the depth
            if ((look.on & (32u | 128u)) != 0 && rio_dome) { rio_dome = false; write_depth(rio_dome_mask ? 1 : 0); }
            if ((look.on & (64u | 128u)) != 0) return;
            if ((look.on & 32u) != 0) { rio_weather::Draw(look.cam, look.view, look.proj, true); return; }
            if ((look.on & 4u) != 0) rio_weather::Draw(look.cam, look.view, look.proj, false);
            if ((look.on & 4u) != 0) rio_weather::Step(rio_sea::light, rio_sea::light[3], (look.on & 8u) != 0 || rio_roofs::Over(look.cam[0], look.cam[1], look.cam[2]), (look.on & 16u) != 0, look.cam, look.view, look.proj);
            if ((look.on & 4u) != 0) rio_umbrella::Fill(rio_weather::air + 72, look.cam, rio_sun_hour, RioGrey(), rio_sun_hour > 0 && (look.on & 16u) == 0);
            if ((look.on & 4u) != 0) rio_posts::Fill(rio_weather::air + 108, look.cam, rio_weather::air + 104, RioPostsOn());
            rio_weather::air[107] = rio_grain;
            if ((look.on & 3u) != 0) RioField(raw);
            if ((look.on & 4u) != 0) RioPadTest(look.at);
            rio_past_world = rio_clean;                        // files/rio_clean: a picture without buttons, map and texts, for films; touches still work
            return;
        }
        if (call.Arg(0) == 0x52490008u) {
            // Revival: the game found a street light picture of the wrong hour.
            const std::uint32_t n = call.Arg(1);
            if (n <= 20 || n % 50 == 0) ARMBAT_LOG_INFO("RioClock", "light set corrected, %u so far", n);
            return;
        }
        if (call.Arg(0) == 0x52490033u) {                      // a post that was hit (rio_posts.h)
            if (const auto* raw = static_cast<const std::byte*>(call.Mapped(call.Arg(1), 20))) { float m[5]; std::memcpy(m, raw, 20); rio_posts::Hit(m); }
            return;
        }
        if (call.Arg(0) == 0x52490031u) {
            const std::byte* raw = call.Mapped(call.Arg(1), 152);
            if (raw != nullptr) rio_weather::Mark(raw);
            return;
        }
        if (call.Arg(0) == 0x52490030u) {
            const std::byte* raw = call.Mapped(call.Arg(1), sizeof(rio_weather::beams));
            if (raw != nullptr) std::memcpy(rio_weather::beams, raw, sizeof(rio_weather::beams));
            return;
        }
        if (call.Arg(0) == 0x52490007u) {
            const std::byte* raw = call.Mapped(call.Arg(1), sizeof(rio_sea::light));
            if (raw != nullptr) std::memcpy(rio_sea::light, raw, sizeof(rio_sea::light));
            return;
        }
        if (call.Arg(0) == 0x52490006u) {
            std::byte* raw = call.Mapped(call.Arg(1), 36);
            if (raw != nullptr) RioPadFrame(raw);
            return;
        }
        if (call.Arg(0) == 0x52490003u && call.Arg(1) != 0) {
            RioBudgetApply(call.Mapped(call.Arg(1), 0xa0));
        }
        if (call.Arg(0) == 0x52490003u) {
            // Revival: the game's performance profile (gPhonePerf). Logged once,
            // every word as int and float, to identify its settings exactly.
            static std::atomic<bool> dumped{false};
            const std::uint32_t perf = call.Arg(1);
            if (perf != 0 && !dumped.exchange(true)) {
                const std::byte* raw = call.Mapped(perf, 0x140);
                if (raw != nullptr) {
                    for (std::uint32_t off = 0; off < 0x140; off += 4) {
                        std::int32_t iv = 0;
                        float fv = 0.0f;
                        std::memcpy(&iv, raw + off, 4);
                        std::memcpy(&fv, raw + off, 4);
                        ARMBAT_LOG_INFO("RioPerf", "+0x%03x int=%d float=%g", off, iv,
                                        static_cast<double>(fv));
                    }
                }
            }
            return;
        }
        if (call.Arg(0) == 0x5249000cu) {
            // a car waits behind a standing one: gap, offset, what it is (1 his, 2 wreck, 3 empty, 4 driven), stands, answer (9 goes round, 1 no
            // place, 2 somebody comes, 3 wall, 8 all four ways taken) and the numbers behind it (tools/squad/squad.c)
            if (const auto* n = reinterpret_cast<const std::int32_t*>(call.Mapped(call.Arg(1), 32))) {
                static std::uint32_t said = 0;
                if (n[4] == 9 || said++ % 8 < 2) ARMBAT_LOG_INFO("RioWay", "gap=%d off=%d what=%d stands=%d answer=%d %d %d car=%x", n[0], n[1], n[2], n[3], n[4], n[5], n[6], n[7]);
            }
            return;
        }
        if (call.Arg(0) == 0x5249000du) {      // key 4120: which parts are drawn, by name (tools/squad/squad.c, drawn())
            static std::map<std::string, std::array<int, 3>> parts;   // how often, distance summed, nearest
            static auto since = std::chrono::steady_clock::now();
            static int all = 0;
            if (const auto* n = reinterpret_cast<const std::uint32_t*>(call.Mapped(call.Arg(1), 20))) {
                std::string name;
                for (int i = 3; i >= 0; --i) {
                    std::string one;
                    if (n[i] != 0 && call.ReadCString(n[i], one, 64)) name += one.substr(0, 26) + "/";
                }
                auto& p = parts[name];
                const int far = static_cast<int>(n[4]);
                if (p[0]++ == 0 || far < p[2]) p[2] = far;
                p[1] += far / 100; ++all;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - since > std::chrono::seconds(4)) {
                std::vector<std::pair<int, std::string>> order;
                for (const auto& [name, p] : parts) order.emplace_back(p[0], name);
                std::sort(order.rbegin(), order.rend());
                ARMBAT_LOG_INFO("RioParts", "%d drawn, %zu names", all, order.size());
                for (std::size_t i = 0; i < order.size() && i < 60; ++i) {
                    const auto& p = parts[order[i].second];
                    ARMBAT_LOG_INFO("RioParts", "%5d avg %d m near %d m %s", p[0], p[1] / p[0], p[2] / 100, order[i].second.c_str());
                }
                parts.clear(); all = 0; since = now;
            }
            return;
        }
        if (call.Arg(0) == 0x5249000eu) {
            if (auto* list = reinterpret_cast<RioLightList*>(call.Mapped(call.Arg(1), sizeof(RioLightList)))) RioLights().Frame(call, list);
            return;
        }
        if (call.Arg(0) == 0x5249000fu) {
            RioShade(static_cast<int>(call.Arg(1)));
            return;
        }
        if (call.Arg(0) == 0x52490021u) { rio_clock2.on = true; rio_clock2.In(static_cast<int>(call.Arg(1) & 63)); return; }
        if (call.Arg(0) == 0x52490022u) { rio_clock2.Out(static_cast<int>(call.Arg(1) & 63)); return; }
        if (call.Arg(0) == 0x52490032u) { rio_mask = call.Arg(1) != 0; return; }
        if (call.Arg(0) == 0x52490020u) {
            const auto* flat = call.Arg(1) != 0 ? call.Mapped(call.Arg(1), 64) : nullptr;
            rio_flat_on = flat != nullptr;
            if (flat != nullptr) std::memcpy(rio_flat, flat, 64);
            return;
        }
        if (call.Arg(0) == 0x5249000au) {
            RioQualityApply(call.Mapped(call.Arg(1), 0xa0));
            return;
        }
        if (call.Arg(0) == 0x52490002u) {
            RioWatch(call, call.Arg(1));
            // Revival signal: sent from the game's HUD update every frame with the
            // player's current vehicle (0 = on foot).
            rio_vehicle.store(call.Arg(1), std::memory_order_relaxed);
            rio_vehicle_beat.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (call.Arg(0) == 0x52490001u) {
            // Revival signal from the patched game, not a GL call: its analog
            // stick ran this frame (the player is on foot); the value is the
            // stick's full-tilt radius in pixels.
            rio_onfoot_beat.fetch_add(1, std::memory_order_relaxed);
            rio_stick_radius.store(static_cast<int>(call.Arg(1)), std::memory_order_relaxed);
            return;
        }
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
        rio_state_known = false;
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int)>("glStencilFunc");
        if (function != nullptr) {
            function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2));
        }
    });
    registry.Add("glStencilFuncSeparate", [](HleCall& call) {
        rio_state_known = false;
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
        rio_state_known = false;
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, unsigned int)>("glStencilOp");
        if (function != nullptr) function(call.Arg(0), call.Arg(1), call.Arg(2));
    });
    registry.Add("glStencilOpSeparate", [](HleCall& call) {
        rio_state_known = false;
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
            // Deleting a buffer resets every binding to it in this context (ES 2.0
            // section 2.9), and a range still mapped from it has nowhere to go.
            // Stale tracking would turn a guest address into a buffer offset or an
            // offset into a host pointer, and a buffer that reuses the name would
            // inherit the old mapping and index bounds.
            const auto* values = reinterpret_cast<const unsigned int*>(names.bytes);
            const std::lock_guard lock(state->mutex);
            for (int i = 0; i < count; ++i) {
                const unsigned int name = values[i];
                if (name == 0) {
                    continue;  // the driver ignores it, and it is what unbound means
                }
                // Only existing keys are assigned, so the iteration stays valid.
                for (const auto& [target, bound] : state->bindings) {
                    if (bound == name) {
                        SetTrackedBinding(*state, target, 0);
                    }
                }
                if (const auto found = state->mappings.find(name); found != state->mappings.end()) {
                    released.push_back(found->second.cell);
                    state->mappings.erase(found);
                }
                state->index_max.erase(name);
            }
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
        for (const std::uint32_t cell : released) {
            if (cell != 0) {
                registry.ReleaseData(cell);
            }
        }
    });
    registry.Add("glBindBuffer", [state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindBuffer");
        static const auto get_integer = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
        if (function == nullptr) {
            return;
        }
        const unsigned int target = call.Arg(0);
        function(target, call.Arg(1));
        // The tracking holds what the driver bound, not what was asked: a refused
        // bind keeps the old binding, and a stale one would turn a guest address
        // into a buffer offset or an offset into a host pointer. The read-back
        // stays -1 when the context lacks the target or there is no context; a
        // name of 2^31 or more reads back negative, so only -1 means unwritten.
        const unsigned int query = BufferBindingQuery(target);
        int bound = -1;
        if (query != 0 && get_integer != nullptr) {
            get_integer(query, &bound);
        }
        if (bound == -1) {
            return;
        }
        const std::lock_guard lock(state->mutex);
        SetTrackedBinding(*state, target, static_cast<std::uint32_t>(bound));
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
        rio_vehicles::Touched(state, call.Arg(0));
            return;
        }
        function(call.Arg(0), size, nullptr, call.Arg(3));
        UpdateIndexMax(state, call.Arg(0), static_cast<std::size_t>(size), true, nullptr);
        rio_vehicles::Touched(state, call.Arg(0));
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
        rio_vehicles::Touched(state, call.Arg(0));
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
    // glMapBufferRange hands the guest a pointer into the driver's buffer. That
    // memory is host memory the guest cannot address, so the range is mapped
    // through a staging cell instead: filled from the driver when the guest asked
    // for the old contents, uploaded back on unmap. Answering null here lost
    // everything an engine wrote through the pointer -- dynamic geometry never
    // reached the GPU while every call counter looked healthy.
    registry.Add("glMapBufferRange", [&registry, state](HleCall& call) {
        const unsigned int target = call.Arg(0);
        const std::int64_t offset = static_cast<std::int32_t>(call.Arg(1));
        const std::int64_t length = static_cast<std::int32_t>(call.Arg(2));
        const unsigned int access = call.Arg(3);
        if (offset < 0 || length <= 0 ||
            static_cast<std::uint64_t>(offset) + static_cast<std::uint64_t>(length) >
                0x7fffffffull ||
            length > static_cast<std::int64_t>(kMaxStagedBytes)) {
            call.Return(0);
            return;
        }
        const std::uint32_t cell = registry.AllocateData(static_cast<std::uint32_t>(length));
        if (cell == 0) {
            call.Return(0);
            return;
        }
        auto* staging = static_cast<std::byte*>(registry.Arena().Ptr(cell));
        if (staging == nullptr) {
            registry.ReleaseData(cell);
            call.Return(0);
            return;
        }
        std::memset(staging, 0, static_cast<std::size_t>(length));
        if ((access & 0x0001u) != 0) {  // GL_MAP_READ_BIT
            ReadBackRange(target, static_cast<std::intptr_t>(offset),
                          static_cast<std::intptr_t>(length), staging);
        }
        std::uint32_t replaced = 0;
        {
            const std::lock_guard lock(state->mutex);
            const std::uint32_t owner = TrackedBinding(*state, target);
            GlesState::Mapping& mapping = state->mappings[owner];
            replaced = mapping.cell;
            mapping.cell = cell;
            mapping.offset = static_cast<std::intptr_t>(offset);
            mapping.length = static_cast<std::intptr_t>(length);
            mapping.buffer = owner;
            mapping.target = target;
            mapping.writable = (access & 0x0002u) != 0;  // GL_MAP_WRITE_BIT
        }
        if (replaced != 0) {
            registry.ReleaseData(replaced);
        }
        call.Return(cell);
    });
    registry.Add("glUnmapBuffer", [&registry, state](HleCall& call) {
        rio_vehicles::Touched(state, call.Arg(0));
        const unsigned int target = call.Arg(0);
        GlesState::Mapping mapping;
        unsigned int owner = 0;
        bool mapped = false;
        {
            const std::lock_guard lock(state->mutex);
            if (FindMapping(*state, target, &mapping, &owner)) {
                state->mappings.erase(owner);
                mapped = true;
            }
        }
        if (!mapped || mapping.cell == 0) {
            call.Return(0);  // the driver answers GL_FALSE for an unmapped target
            return;
        }
        if (mapping.writable) {
            UploadMappedRange(registry, *state, target, mapping, 0, mapping.length);
        }
        registry.ReleaseData(mapping.cell);
        call.Return(1);  // GL_TRUE
    });
    registry.Add("glFlushMappedBufferRange", [&registry, state](HleCall& call) {
        const unsigned int target = call.Arg(0);
        const std::intptr_t offset = static_cast<std::int32_t>(call.Arg(1));
        const std::intptr_t length = static_cast<std::int32_t>(call.Arg(2));
        if (offset < 0 || length <= 0) {
            return;
        }
        GlesState::Mapping mapping;
        unsigned int owner = 0;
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
        UploadMappedRange(registry, *state, target, mapping, offset, length);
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
    registry.Add("glShaderSource", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, const char* const*, const int*)>("glShaderSource");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(1));
        if (count <= 0 || count > 64) {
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
        std::vector<std::string> copies(static_cast<std::size_t>(count));
        std::vector<const char*> strings(static_cast<std::size_t>(count), nullptr);
        std::vector<int> sizes(static_cast<std::size_t>(count), 0);
        for (int i = 0; i < count; ++i) {
            if (pointers[static_cast<std::size_t>(i)] == 0) {
                continue;
            }
            if (lengths[static_cast<std::size_t>(i)] < 0) {
                std::string text;
                if (!call.ReadCString(pointers[static_cast<std::size_t>(i)], text, 1u << 20)) {
                    RejectBuffer("glShaderSource", pointers[static_cast<std::size_t>(i)], 1);
                    return;
                }
                copies[static_cast<std::size_t>(i)] = std::move(text);
            } else {
                const std::size_t length =
                    static_cast<std::size_t>(lengths[static_cast<std::size_t>(i)]);
                const std::byte* source =
                    call.Mapped(pointers[static_cast<std::size_t>(i)], length);
                if (source == nullptr) {
                    RejectBuffer("glShaderSource", pointers[static_cast<std::size_t>(i)], length);
                    return;
                }
                copies[static_cast<std::size_t>(i)].assign(
                    reinterpret_cast<const char*>(source), length);
            }
            strings[static_cast<std::size_t>(i)] = copies[static_cast<std::size_t>(i)].data();
            sizes[static_cast<std::size_t>(i)] =
                static_cast<int>(copies[static_cast<std::size_t>(i)].size());
        }
        // The engine may send its defines and the text apart: look at the whole.
        std::string whole;
        for (const std::string& part : copies) whole += part;
        int pieces = count;
        if (rio_sea::Patch(whole)) {
            pieces = 1;
            strings.assign(1, whole.data());
            sizes.assign(1, static_cast<int>(whole.size()));
        }
        function(call.Arg(0), pieces, strings.data(), sizes.data());
        {
            std::string joined;
            for (int i = 0; i < pieces; ++i) {
                joined.append(strings[static_cast<std::size_t>(i)],
                              static_cast<std::size_t>(sizes[static_cast<std::size_t>(i)]));
            }
            std::lock_guard lock(rio_shader_cache::mutex);
            rio_shader_cache::sources[call.Arg(0)] = std::move(joined);
        }
    });
    registry.Add("glCompileShader", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glCompileShader");
        if (function == nullptr) {
            return;
        }
        {
            // Deferred to the link: a cache hit never needs the compile.
            std::lock_guard lock(rio_shader_cache::mutex);
            if (rio_shader_cache::sources.count(call.Arg(0)) != 0) {
                rio_shader_cache::pending.insert(call.Arg(0));
                return;
            }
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
                         static_cast<std::size_t>(length))) {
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
        if ((call.Arg(2) != 0 && length == nullptr) || (call.Arg(3) != 0 && format == nullptr) ||
            !CheckBuffer("glGetProgramBinary", call.Arg(4), binary,
                         static_cast<std::size_t>(size))) {
            return;
        }
        function(call.Arg(0), size, length, format, binary.bytes);
    });
    registry.Add("glAttachShader", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glAttachShader");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
        std::lock_guard lock(rio_shader_cache::mutex);
        auto& list = rio_shader_cache::attached[call.Arg(0)];
        if (std::find(list.begin(), list.end(), call.Arg(1)) == list.end()) list.push_back(call.Arg(1));
    });
    registry.Add("glDetachShader", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glDetachShader");
        if (function != nullptr) function(call.Arg(0), call.Arg(1));
        std::lock_guard lock(rio_shader_cache::mutex);
        auto& list = rio_shader_cache::attached[call.Arg(0)];
        list.erase(std::remove(list.begin(), list.end(), call.Arg(1)), list.end());
    });
    registry.Add("glLinkProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glLinkProgram");
        if (function == nullptr) {
            return;
        }
        rio_shader_cache::Link(call.Arg(0), function);
        bool sea = false;
        {
            std::lock_guard lock(rio_shader_cache::mutex);
            for (const unsigned int shader : rio_shader_cache::attached[call.Arg(0)]) {
                const auto found = rio_shader_cache::sources.find(shader);
                sea = sea || (found != rio_shader_cache::sources.end() &&
                              (found->second.find(rio_sea::kMark) != std::string::npos));
            }
        }
        if (sea) rio_sea::Linked(call.Arg(0));
    });
    registry.Add("glValidateProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glValidateProgram");
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glUseProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glUseProgram");
        rio_render_machine.store(&call.Machine(), std::memory_order_relaxed);
        if (function != nullptr) function(call.Arg(0));
        rio_vehicles::program = call.Arg(0);
        rio_sea::Used(call.Arg(0));
    });
    registry.Add("glDeleteShader", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDeleteShader");
        if (function != nullptr) function(call.Arg(0));
        std::lock_guard lock(rio_shader_cache::mutex);
        rio_shader_cache::sources.erase(call.Arg(0));
        rio_shader_cache::pending.erase(call.Arg(0));
    });
    registry.Add("glDeleteProgram", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glDeleteProgram");
        if (function != nullptr) function(call.Arg(0));
        rio_vehicles::paints.erase(call.Arg(0));
        rio_sea::Forget(call.Arg(0));
        std::lock_guard lock(rio_shader_cache::mutex);
        rio_shader_cache::attached.erase(call.Arg(0));
        rio_shader_cache::bindings.erase(call.Arg(0));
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
        if (name == 0x8b81 /* GL_COMPILE_STATUS */ || name == 0x8b84 /* GL_INFO_LOG_LENGTH */) {
            std::lock_guard lock(rio_shader_cache::mutex);
            if (rio_shader_cache::pending.count(shader) != 0) {
                // Deferred: compiled at the link, and these sources always build.
                *out = name == 0x8b81 ? 1 : 0;
                return;
            }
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
        if (name == 0x8b86 /* GL_ACTIVE_UNIFORMS */ && *out > 0 &&
            rio_sea::Find(program) != nullptr) {
            --*out;
        }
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
        std::lock_guard lock(rio_shader_cache::mutex);
        rio_shader_cache::bindings[call.Arg(0)] += name + "=" + std::to_string(call.Arg(1)) + ";";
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
        const rio_sea::Program* sea = rio_sea::Find(call.Arg(0));
        const unsigned int index =
            call.Arg(1) + (sea != nullptr && call.Arg(1) >= sea->hidden ? 1u : 0u);
        function(call.Arg(0), index, size, length, components, type,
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

    registry.Add("glVertexAttribPointer", [state](HleCall& call) {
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
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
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
        if (index < state->attribs.size()) {
            const std::lock_guard lock(state->mutex);
            GlesState::ClientArray& array = state->attribs[index];
            array.pointer = call.Arg(5);
            array.buffer = buffer;
            array.size = size;
            array.type = type;
            array.stride = stride;
            array.normalized = (call.Arg(3) & 0xff) != 0;
            array.integer = false;
            state->stale &= ~(1u << index);
        }
        function(index, size, type, static_cast<unsigned char>(call.Arg(3)), stride, pointer);
    });
    registry.Add("glVertexAttribIPointer", [state](HleCall& call) {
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
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        const std::size_t element = AttributeElementSize(type);
        const std::size_t first =
            element != 0 && size > 0 ? element * static_cast<std::size_t>(size) : 1;
        bool ok = true;
        void* pointer =
            OffsetOrPointer(call, call.Arg(4), buffer, first, "glVertexAttribIPointer", &ok);
        if (!ok) {
            return;
        }
        if (index < state->attribs.size()) {
            const std::lock_guard lock(state->mutex);
            GlesState::ClientArray& array = state->attribs[index];
            array.pointer = call.Arg(4);
            array.buffer = buffer;
            array.size = size;
            array.type = type;
            state->stale &= ~(1u << index);
            array.integer = true;
            array.stride = stride;
        }
        function(index, size, type, stride, pointer);
    });
    registry.Add("glEnableVertexAttribArray", [state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int)>("glEnableVertexAttribArray");
        if (function != nullptr) function(call.Arg(0));
        const unsigned int index = call.Arg(0);
        if (index < state->attribs.size()) {
            const std::lock_guard lock(state->mutex);
            state->attribs[index].enabled = true;
        }
    });
    registry.Add("glDisableVertexAttribArray", [state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int)>("glDisableVertexAttribArray");
        if (function != nullptr) function(call.Arg(0));
        const unsigned int index = call.Arg(0);
        if (index < state->attribs.size()) {
            const std::lock_guard lock(state->mutex);
            state->attribs[index].enabled = false;
        }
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
    registry.Add("glGetVertexAttribPointerv", [&registry, state](HleCall& call) {
        SettleArrays(call, state);
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int, void**)>("glGetVertexAttribPointerv");
        if (function == nullptr) {
            return;
        }
        std::uint32_t* out = reinterpret_cast<std::uint32_t*>(call.Mapped(call.Arg(2), 4));
        if (out == nullptr) {
            RejectBuffer("glGetVertexAttribPointerv", call.Arg(2), 4);
            return;
        }
        // The host stores a 64-bit pointer here; the guest cell is 32 bits. With
        // a buffer bound the value is an offset and passes through unchanged,
        // otherwise it is an arena address and has to be rebased.
        void* host = nullptr;
        function(call.Arg(0), call.Arg(1), &host);
        std::uint32_t value = 0;
        if (host != nullptr) {
            std::uint32_t buffer = 0;
            {
                const std::lock_guard lock(state->mutex);
                buffer = state->array_buffer;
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
    registry.Add("glDrawArrays", [state](HleCall& call) {
        const RioShadeDraw shade;
        static const auto function =
            Gl<void (*)(unsigned int, int, int)>("glDrawArrays");
        if (function == nullptr) {
            return;
        }
        const int first = static_cast<int>(call.Arg(1));
        const int count = static_cast<int>(call.Arg(2));
        if (first < 0 || count < 0 || rio_past_world) {
            return;
        }
        if (count > 0 && HasClientArrays(state)) {
            const std::uint64_t max_index = static_cast<std::uint64_t>(first) +
                                            static_cast<std::uint64_t>(count - 1);
            if (!ValidateDrawArrays(call, state, "glDrawArrays", max_index, true)) {
                return;
            }
        }
        SettleArrays(call, state);
        function(call.Arg(0), first, count);
    });
    registry.Add("glDrawElements", [state](HleCall& call) {
        if (rio_units_back != 0) RioSheetBack();
        const RioClockScope clock(RioParts2::kGl);
        const RioShadeDraw shade;
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, const void*)>("glDrawElements");
        if (function == nullptr) {
            return;
        }
        const int count = static_cast<int>(call.Arg(1));
        if (count < 0 || rio_past_world) {
            return;
        }
        ++rio_draws_seen.all;
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->element_buffer;
        }
        if (rio_vehicles::Draw(call, state, call.Arg(0), count, call.Arg(2), call.Arg(3))) {
            ++rio_draws_seen.cars;
            return;
        }
        const std::size_t index_size = IndexSize(call.Arg(2));
        const std::size_t length =
            index_size != 0 ? static_cast<std::size_t>(count) * index_size : 1;
        bool ok = true;
        bool noted_bounded = false;
        std::uint64_t noted_max = 0;
        void* indices = OffsetOrPointer(call, call.Arg(3), buffer, length, "glDrawElements", &ok);
        if (!ok) {
            return;
        }
        // Client-side attributes are read through the indices, so the largest
        // index the draw can reach bounds the range they have to cover. With an
        // element buffer that value comes from the upload-time scan; without
        // one the guest's own index array is read here.
        if (count > 0 && HasClientArrays(state)) {
            bool bounded = false;
            std::uint64_t max_index = 0;
            if (buffer != 0) {
                GlesState::IndexMax bounds;
                bool known = false;
                {
                    const std::lock_guard lock(state->mutex);
                    const auto found = state->index_max.find(buffer);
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
            } else {
                bounded = ScanClientIndices(call, call.Arg(3), count, call.Arg(2), &max_index);
            }
            if (!ValidateDrawArrays(call, state, "glDrawElements", max_index, bounded)) {
                return;
            }
            noted_bounded = bounded;
            noted_max = max_index;
        }
        if (g_rio_draw_notes.load(std::memory_order_relaxed)) {
            g_draws.fetch_add(1, std::memory_order_relaxed);
            if (buffer == 0) {
                NoteArray(call, call.Arg(3), length, true);
            }
            if (noted_bounded) {
                std::vector<std::pair<std::uint32_t, std::size_t>> arrays;
                {
                    const std::lock_guard lock(state->mutex);
                    for (const GlesState::ClientArray& array : state->attribs) {
                        if (array.enabled && array.buffer == 0 && array.size > 0) {
                            const std::size_t element = AttributeElementSize(array.type) * array.size;
                            const std::size_t stride = array.stride > 0 ? array.stride : element;
                            // Interleaved arrays share their memory: one note per vertex, at the lowest address.
                            const std::uint32_t start = array.pointer;
                            bool merged = false;
                            for (auto& [from, size] : arrays) {
                                if (start < from + stride && from < start + stride) {
                                    from = std::min(from, start);
                                    merged = true;
                                }
                            }
                            if (!merged) {
                                arrays.emplace_back(start, noted_max * stride + element);
                            }
                        }
                    }
                }
                for (const auto& [from, size] : arrays) {
                    NoteArray(call, from, size, false);
                }
            }
        }
        if (noted_bounded && buffer == 0 && DrawStatic(call, state, call.Arg(0), count, call.Arg(2), indices, noted_max)) {
            ++rio_draws_seen.city;
            return;
        }
        if (noted_bounded && buffer == 0 && g_rio_compact.load(std::memory_order_relaxed) &&
            DrawCompact(call, state, call.Arg(0), count, call.Arg(2), indices, noted_max)) {
            ++rio_draws_seen.gathered;
            if (rio_draws_named > 0) {
                --rio_draws_named;
                static const auto get = Gl<void (*)(unsigned, int*)>("glGetIntegerv");
                static const auto is = Gl<unsigned char (*)(unsigned)>("glIsEnabled");
                int texture = 0, program = 0, target = 0; get(0x8069, &texture); get(0x8B8D, &program); get(0x8CA6, &target);
                int strides = 0; std::uint32_t at = 0;
                { const std::lock_guard lock(state->mutex); for (const auto& x : state->attribs) if (x.enabled) { strides = x.stride; if (at == 0) at = x.pointer; } }
                ARMBAT_LOG_INFO("RioDraw", "city %d count %d corners %d stride %d at %x texture %d program %d target %d blend %d", g_rio_city_now ? 1 : 0, count, static_cast<int>(noted_max), strides, at, texture, program, target, is(0x0BE2));
            }
            return;
        }
        SettleArrays(call, state);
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
    registry.Add("glEnableClientState", [state](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glEnableClientState");
        if (function != nullptr) {
            function(call.Arg(0));
        }
        const std::lock_guard lock(state->mutex);
        switch (call.Arg(0)) {
            case 0x8074:  // GL_VERTEX_ARRAY
                state->legacy_vertex.enabled = true;
                break;
            case 0x8075:  // GL_NORMAL_ARRAY
                state->legacy_normal.enabled = true;
                break;
            case 0x8076:  // GL_COLOR_ARRAY
                state->legacy_color.enabled = true;
                break;
            case 0x8078:  // GL_TEXTURE_COORD_ARRAY
                state->legacy_texcoord.enabled = true;
                break;
            default:
                break;
        }
    });
    registry.Add("glDisableClientState", [state](HleCall& call) {
        static const auto function = Gl1<void (*)(unsigned int)>("glDisableClientState");
        if (function != nullptr) {
            function(call.Arg(0));
        }
        const std::lock_guard lock(state->mutex);
        switch (call.Arg(0)) {
            case 0x8074:  // GL_VERTEX_ARRAY
                state->legacy_vertex.enabled = false;
                break;
            case 0x8075:  // GL_NORMAL_ARRAY
                state->legacy_normal.enabled = false;
                break;
            case 0x8076:  // GL_COLOR_ARRAY
                state->legacy_color.enabled = false;
                break;
            case 0x8078:  // GL_TEXTURE_COORD_ARRAY
                state->legacy_texcoord.enabled = false;
                break;
            default:
                break;
        }
    });
    registry.Add("glVertexPointer", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glVertexPointer");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glVertexPointer", &ok);
        if (!ok) {
            return;
        }
        // Record the array even when a buffer is bound: the pointer is then an
        // offset, and the zero buffer recorded above would make the draw-time
        // check read guest address 0 and drop every such draw.
        {
            const std::lock_guard lock(state->mutex);
            state->legacy_vertex.pointer = call.Arg(3);
            state->legacy_vertex.buffer = buffer;
            state->legacy_vertex.size = static_cast<int>(call.Arg(0));
            state->legacy_vertex.type = call.Arg(1);
            state->legacy_vertex.stride = static_cast<int>(call.Arg(2));
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glColorPointer", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glColorPointer");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glColorPointer", &ok);
        if (!ok) {
            return;
        }
        // Same as the vertex array: with a buffer bound the pointer is an offset,
        // and leaving the array at buffer 0 makes the draw check reject it.
        {
            const std::lock_guard lock(state->mutex);
            state->legacy_color.pointer = call.Arg(3);
            state->legacy_color.buffer = buffer;
            state->legacy_color.size = static_cast<int>(call.Arg(0));
            state->legacy_color.type = call.Arg(1);
            state->legacy_color.stride = static_cast<int>(call.Arg(2));
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glTexCoordPointer", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glTexCoordPointer");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(3), buffer, 1, "glTexCoordPointer", &ok);
        if (!ok) {
            return;
        }
        // Same as the vertex array: with a buffer bound the pointer is an offset.
        {
            const std::lock_guard lock(state->mutex);
            state->legacy_texcoord.pointer = call.Arg(3);
            state->legacy_texcoord.buffer = buffer;
            state->legacy_texcoord.size = static_cast<int>(call.Arg(0));
            state->legacy_texcoord.type = call.Arg(1);
            state->legacy_texcoord.stride = static_cast<int>(call.Arg(2));
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glNormalPointer", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, int, const void*)>("glNormalPointer");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        bool ok = true;
        void* pointer = OffsetOrPointer(call, call.Arg(2), buffer, 1, "glNormalPointer", &ok);
        if (!ok) {
            return;
        }
        // Same as the vertex array: with a buffer bound the pointer is an offset.
        {
            const std::lock_guard lock(state->mutex);
            state->legacy_normal.pointer = call.Arg(2);
            state->legacy_normal.buffer = buffer;
            state->legacy_normal.size = 3;
            state->legacy_normal.type = call.Arg(0);
            state->legacy_normal.stride = static_cast<int>(call.Arg(1));
        }
        function(call.Arg(0), static_cast<int>(call.Arg(1)), pointer);
    });
    registry.Add("glPointSizePointerOES", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(unsigned int, int, const void*)>("glPointSizePointerOES");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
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
    registry.Add("glMatrixIndexPointerOES", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glMatrixIndexPointerOES");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
        bool ok = true;
        void* pointer =
            OffsetOrPointer(call, call.Arg(3), buffer, 1, "glMatrixIndexPointerOES", &ok);
        if (!ok) {
            return;
        }
        function(static_cast<int>(call.Arg(0)), call.Arg(1), static_cast<int>(call.Arg(2)),
                 pointer);
    });
    registry.Add("glWeightPointerOES", [state](HleCall& call) {
        static const auto function =
            Gl1<void (*)(int, unsigned int, int, const void*)>("glWeightPointerOES");
        if (function == nullptr) {
            return;
        }
        std::uint32_t buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            buffer = state->array_buffer;
        }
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
        if (RioCars().any.load(std::memory_order_relaxed)) {
            const std::lock_guard lock(RioCars().mutex);
            for (int i = 0; i < count; ++i) {
                std::uint32_t name = 0;
                if (call.CopyIn(call.Arg(1) + 4 * static_cast<std::uint32_t>(i), &name, 4)) RioCars().marks.erase(name);
            }
        }
        if (RioLights().Any()) {
            for (int i = 0; i < count; ++i) {
                std::uint32_t name = 0;
                if (call.CopyIn(call.Arg(1) + 4 * static_cast<std::uint32_t>(i), &name, 4)) RioLights().Forget(name);
            }
        }
        function(count, static_cast<const unsigned int*>(names.bytes));
    });
    registry.Add("glBindTexture", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, unsigned int)>("glBindTexture");
        if (function != nullptr) function(call.Arg(0), RioSheetBind(call.Arg(0), call.Arg(1)));
    });
    registry.Add("glActiveTexture", [](HleCall& call) {
        static const auto function = Gl<void (*)(unsigned int)>("glActiveTexture");
        if (call.Arg(0) - 0x84c0u < 32u) rio_unit = call.Arg(0) - 0x84c0u;
        if (function != nullptr) function(call.Arg(0));
    });
    registry.Add("glTexImage2D", [&registry, state](HleCall& call) {
        RioSheetOwn(call.Arg(0));
        RioSheetGone(call.Arg(0));
        RioLightForget(call.Arg(0), static_cast<int>(call.Arg(1)));
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                        const void*)>("glTexImage2D");
        if (function == nullptr) {
            return;
        }
        PixelStore store;
        std::uint32_t unpack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
            unpack_buffer = state->unpack_buffer;
        }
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
            if (call.Arg(8) == 0 && call.Arg(3) >= 512) {
                ARMBAT_LOG_INFO("RioTarget", "picture %ux%u format %x type %x", call.Arg(3), call.Arg(4), call.Arg(6), call.Arg(7));
            }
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
        RioSheetOwn(call.Arg(0));
        RioSheetGone(call.Arg(0));
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, unsigned int,
                        const void*)>("glTexSubImage2D");
        if (function == nullptr) {
            return;
        }
        PixelStore store;
        std::uint32_t unpack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
            unpack_buffer = state->unpack_buffer;
        }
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
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int)>("glTexStorage2D");
        if (function == nullptr) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
    });
    registry.Add("glTexStorage3D", [](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, unsigned int, int, int, int)>(
                "glTexStorage3D");
        if (function == nullptr) return;
        function(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2),
                 static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                 static_cast<int>(call.Arg(5)));
    });
    registry.Add("glTexImage3D", [&registry, state](HleCall& call) {
        static const auto function =
            Gl<void (*)(unsigned int, int, int, int, int, int, int, unsigned int,
                        unsigned int, const void*)>("glTexImage3D");
        if (function == nullptr) return;
        PixelStore store;
        std::uint32_t unpack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
            unpack_buffer = state->unpack_buffer;
        }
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
        std::uint32_t unpack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            store = UnpackStoreLocked(*state);
            unpack_buffer = state->unpack_buffer;
        }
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
        RioSheetOwn(call.Arg(0));
        RioLightForget(call.Arg(0), static_cast<int>(call.Arg(1)));
        const int size = static_cast<int>(call.Arg(6));
        if (size < 0) {
            return;
        }
        const UploadPixels plain(registry, call, state, call.Arg(7),
                                 static_cast<std::size_t>(size), "glCompressedTexImage2D");
        if (!plain.ok()) {
            return;
        }
        std::vector<unsigned char> darker;
        const UploadPixels& data = plain;
        const void* etc = plain.bytes();
        if (RioSheetLoaded(call.Arg(0), static_cast<int>(call.Arg(1)), call.Arg(2) == kEtc1Rgb8Oes && plain.cpu() ? etc : nullptr, static_cast<std::size_t>(size))) return;
        if (call.Arg(2) == kEtc1Rgb8Oes && plain.cpu() && size == 131072 && call.Arg(3) == 512 && RioOldBeam(static_cast<const unsigned char*>(etc), darker)) etc = darker.data();
        // ETC1 is decoded by the container: an old engine ships ETC1 pages, and a
        // newer GPU is not required to accept them. The advertised name is true
        // because this path exists, not because Android promises it.
        // With a pixel unpack buffer bound the argument is an offset inside that
        // buffer object, not a pointer into guest memory. The bytes are read back
        // rather than handed to the driver: a texture needs one representation
        // for its whole life, and an uncompressed update into compressed storage
        // (or the reverse) is not something a driver has to accept. Decoding
        // every ETC1 page here is also what makes the advertised name true on a
        // GPU that has no ETC1 of its own.
        if (call.Arg(2) == kEtc1Rgb8Oes && data.cpu() && RioEtc2State() != 0 &&
            CurrentContextVersion() != 1) {
            // Revival: ETC2 is a superset of ETC1, so an ES 3 driver takes the
            // blocks as they are -- no CPU decode on the render thread, and the
            // texture stays compressed (a sixth of the memory and upload).
            static const auto compressed =
                Gl<void (*)(unsigned int, int, unsigned int, int, int, int, int, const void*)>(
                    "glCompressedTexImage2D");
            if (compressed != nullptr && RioEtc2Upload([&] {
                    compressed(call.Arg(0), static_cast<int>(call.Arg(1)),
                               0x9274 /* GL_COMPRESSED_RGB8_ETC2 */,
                               static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)),
                               static_cast<int>(call.Arg(5)), size, etc);
                })) {
                return;
            }
        }
        if (call.Arg(2) == kEtc1Rgb8Oes) {
            std::vector<unsigned char> staged;
            const void* source = etc;
            if (!data.cpu()) {
                staged.resize(static_cast<std::size_t>(size));
                if (!ReadBackRange(0x88ec /* GL_PIXEL_UNPACK_BUFFER */,
                                   static_cast<std::intptr_t>(call.Arg(7)),
                                   static_cast<std::intptr_t>(size), staged.data())) {
                    return;
                }
                source = staged.data();
            }
            const std::vector<unsigned char> pixels =
                DecodeEtc1(source, static_cast<std::size_t>(size),
                           static_cast<int>(call.Arg(3)), static_cast<int>(call.Arg(4)));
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
        RioSheetOwn(call.Arg(0));
        RioSheetGone(call.Arg(0));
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
        // sub-image stride is its own width because ETC1 blocks start at its
        // origin. A call that addresses a pixel unpack buffer is read back for
        // the same reason as the image call above.
        if (call.Arg(6) == kEtc1Rgb8Oes && data.cpu() && RioEtc2State() == 1 &&
            CurrentContextVersion() != 1) {
            static const auto compressed_sub =
                Gl<void (*)(unsigned int, int, int, int, int, int, unsigned int, int, const void*)>(
                    "glCompressedTexSubImage2D");
            if (compressed_sub != nullptr) {
                compressed_sub(call.Arg(0), static_cast<int>(call.Arg(1)),
                               static_cast<int>(call.Arg(2)), static_cast<int>(call.Arg(3)),
                               static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)),
                               0x9274 /* GL_COMPRESSED_RGB8_ETC2 */, size, data.bytes());
                return;
            }
        }
        if (call.Arg(6) == kEtc1Rgb8Oes) {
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
            const std::vector<unsigned char> pixels =
                DecodeEtc1(source, static_cast<std::size_t>(size),
                           static_cast<int>(call.Arg(4)), static_cast<int>(call.Arg(5)));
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
        RioSheetOwn(call.Arg(0));
        RioSheetGone(call.Arg(0));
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
        // Per-game anisotropic filtering (ARMBAT_ANISO, e.g. "16"): applied
        // whenever a texture gets a mipmapped minification filter, so roads
        // and walls seen at an angle stay sharp. 0 or unset leaves it alone.
        static const float anisotropy = [] {
            // revival: the "Max" picture quality
            if (std::FILE* f = std::fopen(RioFile("rio_quality").c_str(), "r")) {
                float scale; int mip; char who[8] = "";
                const int got = std::fscanf(f, "%f %d %7s", &scale, &mip, who);
                std::fclose(f);
                if (got == 3 && std::strcmp(who, "max") == 0) return 16.0f;
            }
            const char* value = std::getenv("ARMBAT_ANISO");
            return value != nullptr ? static_cast<float>(std::atof(value)) : 0.0f;
        }();
        static const auto parameter_f =
            Gl<void (*)(unsigned int, unsigned int, float)>("glTexParameterf");
        if (function != nullptr) {
            const unsigned int target = call.Arg(0);
            const unsigned int name = call.Arg(1);
            const int value = static_cast<int>(call.Arg(2));
            function(target, name, value);
            if (anisotropy > 1.0f && parameter_f != nullptr && name == 0x2801 &&
                value >= 0x2700 && value <= 0x2703) {  // GL_TEXTURE_MIN_FILTER, *_MIPMAP_*
                parameter_f(target, 0x84fe, anisotropy);  // GL_TEXTURE_MAX_ANISOTROPY_EXT
            }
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
        RioSheetOwn(call.Arg(0));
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
        const auto add_name_array = [&registry](const char* gen_name, const char* del_name) {
            const auto gen = Gl<void (*)(int, unsigned int*)>(gen_name);
            const auto del = Gl<void (*)(int, const unsigned int*)>(del_name);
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
        add_name_array("glGenSamplers", "glDeleteSamplers");
        add_name_array("glGenQueries", "glDeleteQueries");
        add_name_array("glGenTransformFeedbacks", "glDeleteTransformFeedbacks");
        add_name_array("glGenProgramPipelines", "glDeleteProgramPipelines");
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
            // The picture is drawn beside the screen when it is smaller than 1440 lines. With 16 bits of depth, near 0.4 m, two walls less than 40 cm apart change places at 100 m: "trees, some textures in
            // background flicker" (issue 10, 31 Dec; he had 50 %; that he had 16 bits is a guess, the log says it from now on). The window has had 24 since December.
            static const bool fine = [] {                       // 24 bits belong to every OpenGL ES from 3.0 on
                const auto get = Gl<void (*)(unsigned int, int*)>("glGetIntegerv");
                const auto error = Gl<unsigned int (*)()>("glGetError");
                int major = 0;
                if (get != nullptr) get(0x821B, &major);
                if (major < 3 && error != nullptr) error();
                return major >= 3;
            }();
            const unsigned int asked = call.Arg(1), given = asked == 0x81A5 && fine ? 0x81A6 : asked;
            static std::atomic<int> said{0};
            if (said.fetch_add(1) < 12) ARMBAT_LOG_INFO("RioDepth", "buffer beside the screen %ux%u: asked %x, given %x", call.Arg(2), call.Arg(3), asked, given);
            function(call.Arg(0), given, static_cast<int>(call.Arg(2)),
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
        std::uint32_t pack_buffer = 0;
        {
            const std::lock_guard lock(state->mutex);
            store = PackStoreLocked(*state);
            pack_buffer = state->pack_buffer;
        }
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
