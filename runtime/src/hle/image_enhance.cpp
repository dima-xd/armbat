#include "armbat/image_enhance.h"

#include <dlfcn.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "armbat/log.h"

// What this file is for is in the header. The mechanics worth knowing before
// changing anything here:
//
//   * the guest's framebuffer 0 becomes an offscreen target, so every draw the
//     guest makes lands somewhere we can read as a texture without a copy;
//   * at the swap the target is drawn into the real backbuffer with a
//     full-screen triangle, which is one fragment shader over the frame and
//     nothing else;
//   * the guest's GL state is captured and put back around both, because the
//     guest believes it owns the context and will not notice a call it did not
//     make. Only state this file touches is saved: a superset would cost more
//     queries per frame than the pass itself;
//   * when the setting is off, no EGL or GL call is made at all. The path is
//     exactly the one the container had before this module existed.

namespace armbat::image {
namespace {

// GL ES 2.0 constants. The header of the platform's GLES library is not on the
// include path of this translation unit (the rest of the runtime resolves entry
// points through dlsym and never includes a GL header), so the handful of
// values used here are named instead.
constexpr unsigned kFramebuffer = 0x8d40;
constexpr unsigned kRenderbuffer = 0x8d41;
constexpr unsigned kTexture2D = 0x0de1;
constexpr unsigned kRgba = 0x1908;
constexpr unsigned kUnsignedByte = 0x1401;
constexpr unsigned kFloat = 0x1406;
constexpr unsigned kLinear = 0x2601;
constexpr unsigned kClampToEdge = 0x812f;
constexpr unsigned kTextureMinFilter = 0x2801;
constexpr unsigned kTextureMagFilter = 0x2800;
constexpr unsigned kTextureWrapS = 0x2802;
constexpr unsigned kTextureWrapT = 0x2803;
constexpr unsigned kColorAttachment0 = 0x8ce0;
constexpr unsigned kDepthAttachment = 0x8d00;
constexpr unsigned kStencilAttachment = 0x8d20;
constexpr unsigned kDepthComponent16 = 0x81a5;
constexpr unsigned kDepthComponent24Oes = 0x81a6;
constexpr unsigned kStencilIndex8 = 0x8d48;
constexpr unsigned kExtensions = 0x1f03;
constexpr unsigned kVersionString = 0x1f02;
constexpr unsigned kFramebufferComplete = 0x8cd5;
constexpr unsigned kVertexShader = 0x8b31;
constexpr unsigned kFragmentShader = 0x8b30;
constexpr unsigned kCompileStatus = 0x8b81;
constexpr unsigned kLinkStatus = 0x8b82;
constexpr unsigned kTexture0 = 0x84c0;
constexpr unsigned kActiveTexture = 0x84e0;
constexpr unsigned kTextureBinding2D = 0x8069;
constexpr unsigned kArrayBuffer = 0x8892;
constexpr unsigned kArrayBufferBinding = 0x8894;
constexpr unsigned kElementArrayBuffer = 0x8893;
constexpr unsigned kRenderbufferBinding = 0x8caa;
constexpr unsigned kFramebufferBinding = 0x8ca6;
constexpr unsigned kCurrentProgram = 0x8b8d;
constexpr unsigned kViewport = 0x0ba2;
constexpr unsigned kScissorBox = 0x0c10;
constexpr unsigned kColorWritemask = 0x0c23;
constexpr unsigned kTriangles = 0x0004;
constexpr unsigned kBlend = 0x0be2;
constexpr unsigned kDepthTest = 0x0b71;
constexpr unsigned kCullFace = 0x0b44;
constexpr unsigned kStencilTest = 0x0b90;
constexpr unsigned kScissorTest = 0x0c11;
constexpr unsigned kVertexAttribArrayEnabled = 0x8622;
constexpr unsigned kVertexAttribArraySize = 0x8623;
constexpr unsigned kVertexAttribArrayType = 0x8624;
constexpr unsigned kVertexAttribArrayStride = 0x8625;
constexpr unsigned kVertexAttribArrayNormalized = 0x886a;
constexpr unsigned kVertexAttribArrayPointer = 0x8645;

constexpr int kEglWidth = 0x3057;
constexpr int kEglHeight = 0x3056;
constexpr int kEglDepthSize = 0x3025;
constexpr int kEglStencilSize = 0x3026;
constexpr int kEglSampleBuffers = 0x3032;

// AMD's CAS weight. 0.5 keeps an edge crisp without the halo a higher value
// puts around text and thin geometry, which is what most of a menu is.
constexpr float kSharpness = 0.5f;
constexpr float kPeak = -1.0f / (8.0f - 3.0f * kSharpness);

const char* const kVertexSource =
    "attribute vec2 a_pos;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = a_pos * 0.5 + 0.5;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

// FidelityFX CAS (MIT). One tap in the middle and four around it; the amplitude
// of the correction falls off where the neighbourhood is already flat and is
// largest on a soft edge, which is exactly where the stretch to the panel costs
// detail. The weights are per channel, so a saturated edge is not sharpened by
// the brightness of an unrelated channel.
const char* const kFragmentSource =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "uniform vec2 u_texel;\n"
    "uniform float u_peak;\n"
    "void main() {\n"
    "    vec4 c = texture2D(u_frame, v_uv);\n"
    "    vec3 n = texture2D(u_frame, v_uv + vec2(0.0, -u_texel.y)).rgb;\n"
    "    vec3 s = texture2D(u_frame, v_uv + vec2(0.0, u_texel.y)).rgb;\n"
    "    vec3 w = texture2D(u_frame, v_uv + vec2(-u_texel.x, 0.0)).rgb;\n"
    "    vec3 e = texture2D(u_frame, v_uv + vec2(u_texel.x, 0.0)).rgb;\n"
    "    vec3 mn = min(min(min(n, s), min(w, e)), c.rgb);\n"
    "    vec3 mx = max(max(max(n, s), max(w, e)), c.rgb);\n"
    "    vec3 limit = min(mn, vec3(1.0) - mx);\n"
    "    vec3 amp = sqrt(max(limit, vec3(0.0)) / max(mx, vec3(1.0 / 255.0)));\n"
    "    vec3 weight = amp * u_peak;\n"
    "    vec3 sum = weight * (n + s + w + e) + c.rgb;\n"
    "    gl_FragColor = vec4(clamp(sum / (vec3(1.0) + 4.0 * weight), 0.0, 1.0), 1.0);\n"
    "}\n";

// The triangle covers the frame: a third vertex off each corner, so the
// interpolation across it is exact and no quad seam is visible.
constexpr float kPositions[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};

void* GlLibrary() {
    static void* library = [] {
        if (void* es3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL)) {
            return es3;
        }
        return dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    }();
    return library;
}

template <typename Function>
Function Entry(const char* name) {
    void* library = GlLibrary();
    return library != nullptr ? reinterpret_cast<Function>(dlsym(library, name)) : nullptr;
}

template <typename Function>
Function EglEntry(const char* name) {
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    return library != nullptr ? reinterpret_cast<Function>(dlsym(library, name)) : nullptr;
}

// The entry points this file calls. Resolved once: a dlsym per frame would cost
// more than the pass.
struct Gl {
    bool ok = false;
    void (*BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (*GenFramebuffers)(int, unsigned*) = nullptr;
    void (*DeleteFramebuffers)(int, const unsigned*) = nullptr;
    void (*FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    void (*FramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned) = nullptr;
    unsigned (*CheckFramebufferStatus)(unsigned) = nullptr;
    void (*BindTexture)(unsigned, unsigned) = nullptr;
    void (*GenTextures)(int, unsigned*) = nullptr;
    void (*DeleteTextures)(int, const unsigned*) = nullptr;
    void (*TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) =
        nullptr;
    void (*TexParameteri)(unsigned, unsigned, int) = nullptr;
    void (*BindRenderbuffer)(unsigned, unsigned) = nullptr;
    void (*GenRenderbuffers)(int, unsigned*) = nullptr;
    void (*DeleteRenderbuffers)(int, const unsigned*) = nullptr;
    void (*RenderbufferStorage)(unsigned, unsigned, int, int) = nullptr;
    void (*GetIntegerv)(unsigned, int*) = nullptr;
    void (*GetVertexAttribiv)(unsigned, unsigned, int*) = nullptr;
    void (*GetVertexAttribPointerv)(unsigned, unsigned, void**) = nullptr;
    unsigned char (*IsEnabled)(unsigned) = nullptr;
    void (*Enable)(unsigned) = nullptr;
    void (*Disable)(unsigned) = nullptr;
    void (*Viewport)(int, int, int, int) = nullptr;
    void (*Scissor)(int, int, int, int) = nullptr;
    void (*ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char) = nullptr;
    unsigned (*CreateShader)(unsigned) = nullptr;
    void (*ShaderSource)(unsigned, int, const char* const*, const int*) = nullptr;
    void (*CompileShader)(unsigned) = nullptr;
    void (*GetShaderiv)(unsigned, unsigned, int*) = nullptr;
    void (*DeleteShader)(unsigned) = nullptr;
    unsigned (*CreateProgram)() = nullptr;
    void (*AttachShader)(unsigned, unsigned) = nullptr;
    void (*BindAttribLocation)(unsigned, unsigned, const char*) = nullptr;
    void (*LinkProgram)(unsigned) = nullptr;
    void (*GetProgramiv)(unsigned, unsigned, int*) = nullptr;
    void (*DeleteProgram)(unsigned) = nullptr;
    void (*UseProgram)(unsigned) = nullptr;
    int (*GetUniformLocation)(unsigned, const char*) = nullptr;
    void (*Uniform1i)(int, int) = nullptr;
    void (*Uniform1f)(int, float) = nullptr;
    void (*Uniform2f)(int, float, float) = nullptr;
    void (*ActiveTexture)(unsigned) = nullptr;
    void (*BindBuffer)(unsigned, unsigned) = nullptr;
    void (*VertexAttribPointer)(unsigned, int, unsigned, unsigned char, int, const void*) =
        nullptr;
    void (*EnableVertexAttribArray)(unsigned) = nullptr;
    void (*DisableVertexAttribArray)(unsigned) = nullptr;
    void (*DrawArrays)(unsigned, int, int) = nullptr;
    const char* (*GetString)(unsigned) = nullptr;
};

Gl LoadGl() {
    Gl gl;
    gl.BindFramebuffer = Entry<void (*)(unsigned, unsigned)>("glBindFramebuffer");
    gl.GenFramebuffers = Entry<void (*)(int, unsigned*)>("glGenFramebuffers");
    gl.DeleteFramebuffers = Entry<void (*)(int, const unsigned*)>("glDeleteFramebuffers");
    gl.FramebufferTexture2D =
        Entry<void (*)(unsigned, unsigned, unsigned, unsigned, int)>("glFramebufferTexture2D");
    gl.FramebufferRenderbuffer =
        Entry<void (*)(unsigned, unsigned, unsigned, unsigned)>("glFramebufferRenderbuffer");
    gl.CheckFramebufferStatus = Entry<unsigned (*)(unsigned)>("glCheckFramebufferStatus");
    gl.BindTexture = Entry<void (*)(unsigned, unsigned)>("glBindTexture");
    gl.GenTextures = Entry<void (*)(int, unsigned*)>("glGenTextures");
    gl.DeleteTextures = Entry<void (*)(int, const unsigned*)>("glDeleteTextures");
    gl.TexImage2D = Entry<void (*)(unsigned, int, int, int, int, int, unsigned, unsigned,
                                   const void*)>("glTexImage2D");
    gl.TexParameteri = Entry<void (*)(unsigned, unsigned, int)>("glTexParameteri");
    gl.BindRenderbuffer = Entry<void (*)(unsigned, unsigned)>("glBindRenderbuffer");
    gl.GenRenderbuffers = Entry<void (*)(int, unsigned*)>("glGenRenderbuffers");
    gl.DeleteRenderbuffers = Entry<void (*)(int, const unsigned*)>("glDeleteRenderbuffers");
    gl.RenderbufferStorage = Entry<void (*)(unsigned, unsigned, int, int)>("glRenderbufferStorage");
    gl.GetIntegerv = Entry<void (*)(unsigned, int*)>("glGetIntegerv");
    gl.GetVertexAttribiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetVertexAttribiv");
    gl.GetVertexAttribPointerv =
        Entry<void (*)(unsigned, unsigned, void**)>("glGetVertexAttribPointerv");
    gl.IsEnabled = Entry<unsigned char (*)(unsigned)>("glIsEnabled");
    gl.Enable = Entry<void (*)(unsigned)>("glEnable");
    gl.Disable = Entry<void (*)(unsigned)>("glDisable");
    gl.Viewport = Entry<void (*)(int, int, int, int)>("glViewport");
    gl.Scissor = Entry<void (*)(int, int, int, int)>("glScissor");
    gl.ColorMask = Entry<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)>(
        "glColorMask");
    gl.CreateShader = Entry<unsigned (*)(unsigned)>("glCreateShader");
    gl.ShaderSource = Entry<void (*)(unsigned, int, const char* const*, const int*)>(
        "glShaderSource");
    gl.CompileShader = Entry<void (*)(unsigned)>("glCompileShader");
    gl.GetShaderiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetShaderiv");
    gl.DeleteShader = Entry<void (*)(unsigned)>("glDeleteShader");
    gl.CreateProgram = Entry<unsigned (*)()>("glCreateProgram");
    gl.AttachShader = Entry<void (*)(unsigned, unsigned)>("glAttachShader");
    gl.BindAttribLocation = Entry<void (*)(unsigned, unsigned, const char*)>("glBindAttribLocation");
    gl.LinkProgram = Entry<void (*)(unsigned)>("glLinkProgram");
    gl.GetProgramiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetProgramiv");
    gl.DeleteProgram = Entry<void (*)(unsigned)>("glDeleteProgram");
    gl.UseProgram = Entry<void (*)(unsigned)>("glUseProgram");
    gl.GetUniformLocation = Entry<int (*)(unsigned, const char*)>("glGetUniformLocation");
    gl.Uniform1i = Entry<void (*)(int, int)>("glUniform1i");
    gl.Uniform1f = Entry<void (*)(int, float)>("glUniform1f");
    gl.Uniform2f = Entry<void (*)(int, float, float)>("glUniform2f");
    gl.ActiveTexture = Entry<void (*)(unsigned)>("glActiveTexture");
    gl.BindBuffer = Entry<void (*)(unsigned, unsigned)>("glBindBuffer");
    gl.VertexAttribPointer =
        Entry<void (*)(unsigned, int, unsigned, unsigned char, int, const void*)>(
            "glVertexAttribPointer");
    gl.EnableVertexAttribArray = Entry<void (*)(unsigned)>("glEnableVertexAttribArray");
    gl.DisableVertexAttribArray = Entry<void (*)(unsigned)>("glDisableVertexAttribArray");
    gl.DrawArrays = Entry<void (*)(unsigned, int, int)>("glDrawArrays");
    gl.GetString = Entry<const char* (*)(unsigned)>("glGetString");
    gl.ok = gl.BindFramebuffer != nullptr && gl.GenFramebuffers != nullptr &&
            gl.FramebufferTexture2D != nullptr && gl.FramebufferRenderbuffer != nullptr &&
            gl.CheckFramebufferStatus != nullptr && gl.BindTexture != nullptr &&
            gl.GenTextures != nullptr && gl.TexImage2D != nullptr &&
            gl.TexParameteri != nullptr && gl.BindRenderbuffer != nullptr &&
            gl.GenRenderbuffers != nullptr && gl.RenderbufferStorage != nullptr &&
            gl.GetIntegerv != nullptr && gl.GetVertexAttribiv != nullptr &&
            gl.GetVertexAttribPointerv != nullptr && gl.IsEnabled != nullptr &&
            gl.Enable != nullptr && gl.Disable != nullptr && gl.Viewport != nullptr &&
            gl.Scissor != nullptr && gl.ColorMask != nullptr && gl.CreateShader != nullptr &&
            gl.ShaderSource != nullptr && gl.CompileShader != nullptr &&
            gl.GetShaderiv != nullptr && gl.CreateProgram != nullptr &&
            gl.AttachShader != nullptr && gl.BindAttribLocation != nullptr &&
            gl.LinkProgram != nullptr && gl.GetProgramiv != nullptr &&
            gl.UseProgram != nullptr && gl.GetUniformLocation != nullptr &&
            gl.Uniform1i != nullptr && gl.Uniform1f != nullptr && gl.Uniform2f != nullptr &&
            gl.ActiveTexture != nullptr && gl.BindBuffer != nullptr &&
            gl.VertexAttribPointer != nullptr && gl.EnableVertexAttribArray != nullptr &&
            gl.DisableVertexAttribArray != nullptr && gl.DrawArrays != nullptr;
    if (!gl.ok) {
        // Every entry point above is core ES 2.0, so a gap means the library
        // this process resolved against is not the driver it expects to be.
        // Saying so once is the difference between "the setting does nothing"
        // and a null call that takes the process down.
        ARMBAT_LOG_WARN("Armbat", "image: GL entry points missing, the pass stays off");
    }
    return gl;
}

Gl& Table() {
    static Gl table = LoadGl();
    return table;
}

bool HasExtension(Gl& gl, const char* name) {
    if (gl.GetString == nullptr) {
        return false;
    }
    const char* list = gl.GetString(kExtensions);
    return list != nullptr && std::strstr(list, name) != nullptr;
}

struct Egl {
    int (*QuerySurface)(void*, void*, int, int*) = nullptr;
    int (*GetConfigAttrib)(void*, void*, int, int*) = nullptr;
};

Egl& EglTable() {
    static Egl table = [] {
        Egl egl;
        egl.QuerySurface = EglEntry<int (*)(void*, void*, int, int*)>("eglQuerySurface");
        egl.GetConfigAttrib =
            EglEntry<int (*)(void*, void*, int, int*)>("eglGetConfigAttrib");
        return egl;
    }();
    return table;
}

// The offscreen frame. The GL objects belong to the context: they survive a new
// window surface and die with the context, which is why Forget() drops them
// without a call.
struct Target {
    bool ready = false;
    bool failed = false;
    unsigned framebuffer = 0;
    unsigned color = 0;
    unsigned depth = 0;
    unsigned stencil = 0;
    int width = 0;
    int height = 0;
};

struct Program {
    bool tried = false;
    unsigned id = 0;
    int texel = -1;
    int frame = -1;
    int peak = -1;
};

// The window of an application that presents from Java. There is no
// eglCreateWindowSurface on this path, so the container never learns the surface
// and cannot hand the guest an offscreen frame the way the native path does; the
// window is measured on the first presented frame and an offscreen target of the
// same size is bound from then on, so the frame is never copied at all.

struct State {
    Mode mode = Mode::Off;
    void* display = nullptr;
    void* surface = nullptr;
    void* current = nullptr;
    int depth_bits = 0;
    int stencil_bits = 0;
    // The thread the frame belongs to. A second context on another thread is
    // never handed the frame: the objects and the bookkeeping here are owned by
    // one thread, and a worker context drawing offscreen has nothing to present.
    std::thread::id owner{};
    Target target;
    Program program;
};

State g_state;

// Client version of the context this thread made current, as the guest asked
// EGL for it. Anything below 2.0 keeps the pass away from GL entirely. It is
// per thread and not one global because a frame belongs to the thread that
// presents it: a loader that probes with a 1.x context and then draws with a
// 2.0 one would otherwise switch the pass off for the whole process, which is
// exactly what a Unity title did.
thread_local int t_version = 1;

// Set while a Java-presented frame is being sharpened. A second entry from the
// same thread would otherwise capture the state of the pass itself.
thread_local bool t_presenting = false;

// The frame of an application that presents from Java. Such an application
// builds its context and its window surface itself, so the container never sees
// either and there is nothing to redirect the way SurfaceCreated does for a
// native swap. The redirect still works, one step later: the first presented
// frame tells the pass the size of the window, and from the next
// glBindFramebuffer(0) on this thread the frame is drawn here instead.
thread_local Target t_java;

// Live contexts and the version each was created with. A share group may hold
// several, and only the ones this module saw created are known; an unknown one
// is treated as 1.x, which costs sharpening and never a crash.
struct ContextEntry {
    void* context = nullptr;
    int version = 0;
};
ContextEntry g_context_versions[8];

// Contexts are created and destroyed from whichever thread the guest starts
// them on, while a lookup happens on the thread that makes one current. The
// lock is taken on those events only, never per frame.
std::mutex g_context_mutex;

// GL objects are shared between the contexts of one share group, and nothing
// here tracks the group, so the count is the only honest signal that the
// objects are gone.
int g_contexts = 0;

// Where this run writes down the GL API the guest asked EGL for, and what it
// has written so far. Every context here is owned by one thread, but the file
// is not: contexts are created from whichever thread the guest starts one on,
// so this is the one piece of state that needs a lock, and it is taken once per
// context, never per frame.
std::mutex g_probe_mutex;
std::string g_probe_path;
unsigned g_probe_mask = 0;

// Records `client_version` for the library to show after the run. The mask is
// what the file holds: an application that probes with an ES 1.x context and
// then draws with a 2.0 one is exactly the case worth reporting as both.
void NoteApi(int client_version) {
    const unsigned mask = client_version >= 2 ? 2u : 1u;
    std::lock_guard<std::mutex> lock(g_probe_mutex);
    if (g_probe_path.empty() || (g_probe_mask & mask) != 0) {
        return;
    }
    g_probe_mask |= mask;
    if (std::FILE* file = std::fopen(g_probe_path.c_str(), "wb")) {
        std::fputc('0' + static_cast<int>(g_probe_mask), file);
        std::fclose(file);
    }
}

// The guest's GL state, as far as this file touches it. Captured before the
// pass and restored after, so the guest never learns the pass ran.
struct DrawState {
    int framebuffer = 0;
    int viewport[4] = {0, 0, 0, 0};
    int scissor[4] = {0, 0, 0, 0};
    int color_mask[4] = {1, 1, 1, 1};
    int program = 0;
    int active_texture = kTexture0;
    int texture = 0;
    int array_buffer = 0;
    int element_array_buffer = 0;
    int renderbuffer = 0;
    int attrib_enabled = 0;
    int attrib_size = 0;
    int attrib_type = 0;
    int attrib_stride = 0;
    int attrib_normalized = 0;
    void* attrib_pointer = nullptr;
    int blend = 0;
    int depth = 0;
    int cull = 0;
    int stencil = 0;
    int scissor_test = 0;
};

void Capture(Gl& gl, DrawState& state) {
    gl.GetIntegerv(kFramebufferBinding, &state.framebuffer);
    gl.GetIntegerv(kViewport, state.viewport);
    gl.GetIntegerv(kScissorBox, state.scissor);
    gl.GetIntegerv(kColorWritemask, state.color_mask);
    gl.GetIntegerv(kCurrentProgram, &state.program);
    gl.GetIntegerv(kActiveTexture, &state.active_texture);
    gl.GetIntegerv(kArrayBufferBinding, &state.array_buffer);
    gl.GetIntegerv(kElementArrayBuffer, &state.element_array_buffer);
    gl.GetIntegerv(kRenderbufferBinding, &state.renderbuffer);
    gl.GetVertexAttribiv(0, kVertexAttribArrayEnabled, &state.attrib_enabled);
    gl.GetVertexAttribiv(0, kVertexAttribArraySize, &state.attrib_size);
    gl.GetVertexAttribiv(0, kVertexAttribArrayType, &state.attrib_type);
    gl.GetVertexAttribiv(0, kVertexAttribArrayStride, &state.attrib_stride);
    gl.GetVertexAttribiv(0, kVertexAttribArrayNormalized, &state.attrib_normalized);
    gl.GetVertexAttribPointerv(0, kVertexAttribArrayPointer, &state.attrib_pointer);
    // The texture binding is per unit, so the unit has to be the one that was
    // active when the guest set it. glActiveTexture is cheap and the guest's
    // own active unit goes back afterwards.
    gl.ActiveTexture(kTexture0);
    gl.GetIntegerv(kTextureBinding2D, &state.texture);
    gl.ActiveTexture(static_cast<unsigned>(state.active_texture));
    state.blend = gl.IsEnabled(kBlend) != 0;
    state.depth = gl.IsEnabled(kDepthTest) != 0;
    state.cull = gl.IsEnabled(kCullFace) != 0;
    state.stencil = gl.IsEnabled(kStencilTest) != 0;
    state.scissor_test = gl.IsEnabled(kScissorTest) != 0;
}

void ApplyEnabled(Gl& gl, unsigned name, bool enabled) {
    if (enabled) {
        gl.Enable(name);
    } else {
        gl.Disable(name);
    }
}

void Restore(Gl& gl, const DrawState& state) {
    gl.BindFramebuffer(kFramebuffer, static_cast<unsigned>(state.framebuffer));
    gl.Viewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
    gl.Scissor(state.scissor[0], state.scissor[1], state.scissor[2], state.scissor[3]);
    gl.ColorMask(state.color_mask[0] != 0, state.color_mask[1] != 0,
                 state.color_mask[2] != 0, state.color_mask[3] != 0);
    ApplyEnabled(gl, kBlend, state.blend != 0);
    ApplyEnabled(gl, kDepthTest, state.depth != 0);
    ApplyEnabled(gl, kCullFace, state.cull != 0);
    ApplyEnabled(gl, kStencilTest, state.stencil != 0);
    ApplyEnabled(gl, kScissorTest, state.scissor_test != 0);
    gl.UseProgram(static_cast<unsigned>(state.program));
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, static_cast<unsigned>(state.texture));
    gl.ActiveTexture(static_cast<unsigned>(state.active_texture));
    gl.BindRenderbuffer(kRenderbuffer, static_cast<unsigned>(state.renderbuffer));
    gl.BindBuffer(kArrayBuffer, static_cast<unsigned>(state.array_buffer));
    gl.BindBuffer(kElementArrayBuffer, static_cast<unsigned>(state.element_array_buffer));
    // The pointer is restored after the binding it was set under, or it would
    // be interpreted as an offset into a buffer the guest never bound.
    gl.VertexAttribPointer(0, state.attrib_size, static_cast<unsigned>(state.attrib_type),
                           static_cast<unsigned char>(state.attrib_normalized),
                           state.attrib_stride, state.attrib_pointer);
    if (state.attrib_enabled != 0) {
        gl.EnableVertexAttribArray(0);
    } else {
        gl.DisableVertexAttribArray(0);
    }
}

// One fullscreen triangle through the sharpening pass, into the framebuffer
// that is bound right now. The caller has already snapshotted the guest's state.
void DrawFrame(Gl& gl, unsigned texture, int x, int y, int width, int height) {
    gl.Viewport(x, y, width, height);
    gl.Disable(kBlend);
    gl.Disable(kDepthTest);
    gl.Disable(kCullFace);
    gl.Disable(kStencilTest);
    gl.Disable(kScissorTest);
    gl.UseProgram(g_state.program.id);
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, texture);
    gl.Uniform1i(g_state.program.frame, 0);
    gl.Uniform2f(g_state.program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    gl.Uniform1f(g_state.program.peak, kPeak);
    gl.BindBuffer(kArrayBuffer, 0);
    gl.EnableVertexAttribArray(0);
    gl.VertexAttribPointer(0, 2, kFloat, 0, 0, kPositions);
    gl.DrawArrays(kTriangles, 0, 3);
}

void ReleaseTarget(Gl& gl, Target& target) {
    if (target.framebuffer != 0 && gl.DeleteFramebuffers != nullptr) {
        gl.DeleteFramebuffers(1, &target.framebuffer);
    }
    if (target.color != 0 && gl.DeleteTextures != nullptr) {
        gl.DeleteTextures(1, &target.color);
    }
    if ((target.depth != 0 || target.stencil != 0) && gl.DeleteRenderbuffers != nullptr) {
        if (target.depth != 0) {
            gl.DeleteRenderbuffers(1, &target.depth);
        }
        if (target.stencil != 0) {
            gl.DeleteRenderbuffers(1, &target.stencil);
        }
    }
    target = Target{};
}

// Builds an offscreen frame at the given size. Runs inside a snapshot of the
// guest's state, because it binds a texture, a renderbuffer and the framebuffer
// itself.
bool BuildTarget(Gl& gl, Target& target, int width, int height, int depth_bits,
                 int stencil_bits) {
    target.width = width;
    target.height = height;
    gl.GenFramebuffers(1, &target.framebuffer);
    gl.GenTextures(1, &target.color);
    // The guest's active unit is not necessarily zero, and the snapshot only
    // covers unit zero's binding; the texture this pass samples is bound there.
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, target.color);
    gl.TexImage2D(kTexture2D, 0, static_cast<int>(kRgba), width, height, 0, kRgba,
                  kUnsignedByte, nullptr);
    gl.TexParameteri(kTexture2D, kTextureMinFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureMagFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureWrapS, static_cast<int>(kClampToEdge));
    gl.TexParameteri(kTexture2D, kTextureWrapT, static_cast<int>(kClampToEdge));
    gl.BindFramebuffer(kFramebuffer, target.framebuffer);
    gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, target.color, 0);
    // The guest's configuration is the promise the frame is drawn under: a
    // scene without the stencil it asked for draws every shadow volume twice.
    // Depth keeps the guest's precision where the driver has it, because a
    // 16-bit buffer turns distant geometry in an old 3D game into z-fighting.
    int built_depth = 0;
    if (depth_bits > 0) {
        const bool depth24 = depth_bits > 16 && HasExtension(gl, "GL_OES_depth24");
        built_depth = depth24 ? 24 : 16;
        gl.GenRenderbuffers(1, &target.depth);
        gl.BindRenderbuffer(kRenderbuffer, target.depth);
        gl.RenderbufferStorage(kRenderbuffer,
                               depth24 ? kDepthComponent24Oes : kDepthComponent16, width,
                               height);
        gl.FramebufferRenderbuffer(kFramebuffer, kDepthAttachment, kRenderbuffer, target.depth);
    }
    if (stencil_bits > 0) {
        gl.GenRenderbuffers(1, &target.stencil);
        gl.BindRenderbuffer(kRenderbuffer, target.stencil);
        gl.RenderbufferStorage(kRenderbuffer, kStencilIndex8, width, height);
        gl.FramebufferRenderbuffer(kFramebuffer, kStencilAttachment, kRenderbuffer,
                                   target.stencil);
    }
    const unsigned status = gl.CheckFramebufferStatus(kFramebuffer);
    target.ready = status == kFramebufferComplete;
    if (!target.ready) {
        ARMBAT_LOG_WARN("Armbat", "image: offscreen frame incomplete (0x%x), passing through",
                        status);
        ReleaseTarget(gl, target);
        return false;
    }
    ARMBAT_LOG_INFO("Armbat", "image: offscreen frame %dx%d depth=%d stencil=%d", width, height,
                    built_depth, stencil_bits > 0 ? 8 : 0);
    return true;
}

// Makes the target match the surface, if a context is current. Answers false
// when the frame cannot be taken over at all, which leaves the guest on the
// real backbuffer.
bool EnsureTarget(Gl& gl) {
    Target& target = g_state.target;
    if (!gl.ok || g_state.surface == nullptr) {
        return false;
    }
    // A frame that belongs to another thread is not this thread's to rebuild.
    if (target.ready && g_state.owner != std::this_thread::get_id()) {
        return false;
    }
    Egl& egl = EglTable();
    if (egl.QuerySurface == nullptr) {
        return false;
    }
    int width = 0;
    int height = 0;
    if (egl.QuerySurface(g_state.display, g_state.surface, kEglWidth, &width) == 0 ||
        egl.QuerySurface(g_state.display, g_state.surface, kEglHeight, &height) == 0) {
        return false;
    }
    // A surface with no size yet has nothing to redirect; the next bind or swap
    // asks again.
    if (width <= 0 || height <= 0 || target.failed) {
        return false;
    }
    if (target.ready && target.width == width && target.height == height) {
        return true;
    }
    DrawState saved;
    Capture(gl, saved);
    if (target.ready) {
        // A deleted object cannot stay bound; the caller binds the new frame
        // right after this returns.
        gl.BindFramebuffer(kFramebuffer, 0);
        ReleaseTarget(gl, target);
    }
    const bool built = BuildTarget(gl, target, width, height, g_state.depth_bits,
                                   g_state.stencil_bits);
    Restore(gl, saved);
    if (!built) {
        // The driver refused the frame once and will refuse it again; retrying
        // on every bind would cost more than the pass it replaces.
        g_state.target.failed = true;
    } else {
        g_state.owner = std::this_thread::get_id();
    }
    return built;
}

// Compiles the pass. Answers false when the driver refuses it, in which case
// the guest keeps the real backbuffer and the container is where it was before
// this feature existed.
bool EnsureProgram(Gl& gl) {
    Program& program = g_state.program;
    if (program.tried) {
        return program.id != 0;
    }
    program.tried = true;
    const auto compile = [&gl](unsigned type, const char* source) -> unsigned {
        const unsigned shader = gl.CreateShader(type);
        gl.ShaderSource(shader, 1, &source, nullptr);
        gl.CompileShader(shader);
        int status = 0;
        gl.GetShaderiv(shader, kCompileStatus, &status);
        if (status == 0) {
            ARMBAT_LOG_WARN("Armbat", "image: %s shader was refused",
                            type == kVertexShader ? "vertex" : "fragment");
            if (gl.DeleteShader != nullptr) {
                gl.DeleteShader(shader);
            }
            return 0;
        }
        return shader;
    };
    const unsigned vertex = compile(kVertexShader, kVertexSource);
    const unsigned fragment = vertex != 0 ? compile(kFragmentShader, kFragmentSource) : 0;
    if (fragment == 0) {
        if (vertex != 0 && gl.DeleteShader != nullptr) {
            gl.DeleteShader(vertex);
        }
        return false;
    }
    const unsigned id = gl.CreateProgram();
    gl.AttachShader(id, vertex);
    gl.AttachShader(id, fragment);
    gl.BindAttribLocation(id, 0, "a_pos");
    gl.LinkProgram(id);
    if (gl.DeleteShader != nullptr) {
        gl.DeleteShader(vertex);
        gl.DeleteShader(fragment);
    }
    int status = 0;
    gl.GetProgramiv(id, kLinkStatus, &status);
    if (status == 0) {
        ARMBAT_LOG_WARN("Armbat", "image: pass was not linked, passing through");
        if (gl.DeleteProgram != nullptr) {
            gl.DeleteProgram(id);
        }
        return false;
    }
    program.id = id;
    program.frame = gl.GetUniformLocation(id, "u_frame");
    program.texel = gl.GetUniformLocation(id, "u_texel");
    program.peak = gl.GetUniformLocation(id, "u_peak");
    ARMBAT_LOG_INFO("Armbat", "image: sharpening pass ready");
    return true;
}

}  // namespace

void Configure(int mode) {
    const Mode next = mode == static_cast<int>(Mode::Sharpen) ? Mode::Sharpen : Mode::Off;
    if (next == g_state.mode) {
        return;
    }
    g_state.mode = next;
    ARMBAT_LOG_INFO("Armbat", "image: sharpening %s",
                    next == Mode::Sharpen ? "on" : "off");
}

Mode Current() {
    return g_state.mode;
}

bool Enabled() {
    return g_state.mode == Mode::Sharpen;
}

namespace {

// The pass may only touch GL in a context that really offers ES 2.0. Enabled()
// stays the user's setting, because a surface is recorded before any context is
// current and that bookkeeping must not depend on the version.
bool Sharpenable() {
    return g_state.mode == Mode::Sharpen && t_version >= 2;
}

}  // namespace

void SurfaceCreated(void* display, void* config, void* surface) {
    if (!Enabled() || surface == nullptr) {
        return;
    }
    g_state.display = display;
    g_state.surface = surface;
    g_state.depth_bits = 0;
    g_state.stencil_bits = 0;
    Egl& egl = EglTable();
    if (egl.GetConfigAttrib == nullptr || config == nullptr) {
        return;
    }
    int depth = 0;
    int stencil = 0;
    int samples = 0;
    egl.GetConfigAttrib(display, config, kEglDepthSize, &depth);
    egl.GetConfigAttrib(display, config, kEglStencilSize, &stencil);
    g_state.depth_bits = depth;
    g_state.stencil_bits = stencil;
    // A multisampled window cannot be reproduced by an ES 2.0 offscreen frame,
    // and the platform picks such a configuration for some surfaces. The frame
    // is redirected anyway: a slightly aliased edge is worth less than the
    // sharpening of every edge, and the setting is the user's to refuse.
    if (egl.GetConfigAttrib(display, config, kEglSampleBuffers, &samples) != 0 && samples > 0) {
        ARMBAT_LOG_WARN("Armbat",
                        "image: window is multisampled, the pass renders it without MSAA");
    }
}

void SurfaceDestroyed(void* surface) {
    if (g_state.surface == surface) {
        g_state.surface = nullptr;
    }
    if (g_state.current == surface) {
        g_state.current = nullptr;
    }
}

void CurrentSurface(void* surface) {
    g_state.current = surface;
}

unsigned FramebufferFor(unsigned requested) {
    if (requested != 0 || !Enabled()) {
        return requested;
    }
    if (g_state.surface == nullptr) {
        // No window was ever created through the container: the application
        // presents from Java, and its frame is redirected once PresentNow() has
        // measured the window.
        return t_java.ready ? t_java.framebuffer : requested;
    }
    if (!Sharpenable() || g_state.current != g_state.surface) {
        return requested;
    }
    Gl& gl = Table();
    if (!gl.ok) {
        return requested;
    }
    if (!EnsureTarget(gl)) {
        return requested;
    }
    return g_state.target.ready ? g_state.target.framebuffer : requested;
}

bool IsInternalFramebuffer(unsigned id) {
    return id != 0 && (id == g_state.target.framebuffer || id == t_java.framebuffer);
}

// A swap is the one moment that proves the guest finished a frame in this
// context, so it is the honest place to say the setting does not apply here:
// an ES 1.x context is the guest's choice and the pass never touches it.
void ReportEs1() {
    static bool reported = false;
    if (reported) {
        return;
    }
    reported = true;
    ARMBAT_LOG_INFO("Armbat",
                    "image: guest context is OpenGL ES 1.x, sharpening needs 2.0 "
                    "(setting ignored)");
}

void Present(void* /*display*/, void* surface) {
    if (g_state.mode != Mode::Sharpen || surface == nullptr || surface != g_state.surface) {
        return;
    }
    if (!Sharpenable()) {
        ReportEs1();
        return;
    }
    Gl& gl = Table();
    if (!gl.ok) {
        return;
    }
    // The frame is built here and not at eglMakeCurrent, which is where this
    // used to happen. A driver initialises its per-context dispatch on the first
    // GL call, and a call made from inside the EGL callback that just installed
    // the context is the first one this process ever makes; on the phone this
    // feature was developed on that showed up as a jump through a null dispatch
    // entry. By the time a swap arrives the guest has already drawn a frame, so
    // the driver is warm and the call sits where every engine expects GL work.
    if (!EnsureTarget(gl) || !g_state.target.ready) {
        return;
    }
    if (g_state.owner != std::this_thread::get_id()) {
        return;
    }
    // A surface that changed size since the frame was built means the guest
    // drew somewhere this pass knows nothing about; the next bind of the window
    // rebuilds it, and this frame is left exactly as the guest presented it.
    Egl& egl = EglTable();
    int width = 0;
    int height = 0;
    if (egl.QuerySurface == nullptr ||
        egl.QuerySurface(g_state.display, surface, kEglWidth, &width) == 0 ||
        egl.QuerySurface(g_state.display, surface, kEglHeight, &height) == 0 ||
        width != g_state.target.width || height != g_state.target.height) {
        return;
    }
    // The frame is only the guest's if the window really was its draw target.
    // Zero is the platform's default and a guest may never bind it explicitly,
    // which is what the takeover below is for; a guest that wrote into one of
    // its own targets instead presents what it wrote.
    int bound = 0;
    gl.GetIntegerv(kFramebufferBinding, &bound);
    if (static_cast<unsigned>(bound) != g_state.target.framebuffer) {
        // The frame that just ended did not go into this pass's frame: it is the
        // first one of a window, or the guest draws into targets of its own.
        // Taking the window over now is what makes a guest that never binds
        // framebuffer zero work at all: the binding survives the swap, so the
        // next frame lands here and every frame after it is sharpened. The
        // frame on screen is left exactly as the guest presented it.
        if (bound == 0) {
            gl.BindFramebuffer(kFramebuffer, g_state.target.framebuffer);
        }
        return;
    }
    if (!EnsureProgram(gl)) {
        return;
    }
    const Target& target = g_state.target;
    DrawState saved;
    Capture(gl, saved);
    gl.BindFramebuffer(kFramebuffer, 0);
    DrawFrame(gl, target.color, 0, 0, target.width, target.height);
    Restore(gl, saved);
    // One line, once: without it the log cannot tell a pass that runs from a
    // setting that never reached the window.
    static bool announced = false;
    if (!announced) {
        announced = true;
        ARMBAT_LOG_INFO("Armbat", "image: sharpening the presented frame %dx%d",
                        static_cast<int>(target.width), static_cast<int>(target.height));
    }
}

namespace {

// Whether the context this thread has current is 2.0 or newer.
//
// An application that presents from Java never calls eglCreateContext through
// the container, so the version has to come from the driver. Only glGetString is
// asked, because it exists in 1.x as well: in a 1.x context every 2.0 entry
// point is an empty dispatch slot, and calling one is a jump through null rather
// than an error. Anything the string does not clearly call 2.0 or 3.x is
// treated as 1.x.
bool ContextIsModern(Gl& gl) {
    if (gl.GetString == nullptr) {
        return false;
    }
    const char* version = gl.GetString(kVersionString);
    return version != nullptr &&
        (std::strncmp(version, "OpenGL ES 2", 11) == 0 ||
         std::strncmp(version, "OpenGL ES 3", 11) == 0);
}

}  // namespace

void PresentNow() {
    if (g_state.mode != Mode::Sharpen) {
        return;
    }
    // Re-entrancy is not a defensive nicety here: a nested call would capture
    // state that belongs to the pass and copy the picture it is drawing.
    if (t_presenting) {
        return;
    }
    if (t_java.failed) {
        // The driver refused the redirect once; asking again every frame would
        // cost more than the pass it replaces.
        return;
    }
    Gl& gl = Table();
    if (!gl.ok) {
        return;
    }
    if (!ContextIsModern(gl)) {
        ReportEs1();
        return;
    }
    int viewport[4] = {0, 0, 0, 0};
    gl.GetIntegerv(kViewport, viewport);
    const int x = viewport[0];
    const int y = viewport[1];
    const int width = viewport[2];
    const int height = viewport[3];
    if (width <= 0 || height <= 0) {
        return;
    }
    int bound = 0;
    gl.GetIntegerv(kFramebufferBinding, &bound);
    if (bound != 0 && static_cast<unsigned>(bound) != t_java.framebuffer) {
        // Either the native path redirected the window and Present() sharpens it
        // on the swap, or the application ended its frame in a target of its
        // own. Reading the window in both cases would sharpen a picture that is
        // not the frame just drawn.
        return;
    }
    if (!EnsureProgram(gl)) {
        return;
    }
    // Taking the window over, once and for all following frames. The binding is
    // context state and survives the swap, so the next frame the application
    // draws lands here even if it never binds a framebuffer itself; a driver
    // that refuses to copy its own window into a texture (GL_INVALID_OPERATION
    // on this phone, no multisampling involved) leaves no other way to see the
    // frame at all. Deliberately outside the state capture: this binding is
    // meant to outlive the call.
    const auto adopt = [&gl]() {
        if (t_java.ready) {
            gl.BindFramebuffer(kFramebuffer, t_java.framebuffer);
        }
    };
    if (!t_java.ready) {
        // The window is measured here and taken over for every following frame.
        // This one is left exactly as the application presented it.
        DrawState saved;
        Capture(gl, saved);
        int depth = 0;
        int stencil = 0;
        gl.GetIntegerv(0x0d56 /* GL_DEPTH_BITS */, &depth);
        gl.GetIntegerv(0x0d57 /* GL_STENCIL_BITS */, &stencil);
        const bool built = BuildTarget(gl, t_java, width, height, depth, stencil);
        Restore(gl, saved);
        if (!built) {
            t_java.failed = true;
            return;
        }
        ARMBAT_LOG_INFO("Armbat",
                        "image: java window %dx%d taken over, sharpened from the next frame",
                        width, height);
        adopt();
        return;
    }
    if (width != t_java.width || height != t_java.height) {
        // The window changed size, a rotation most likely. The target is rebuilt
        // on the next frame; this one stays the size it was drawn at.
        DrawState saved;
        Capture(gl, saved);
        gl.BindFramebuffer(kFramebuffer, 0);
        ReleaseTarget(gl, t_java);
        Restore(gl, saved);
        return;
    }
    if (static_cast<unsigned>(bound) == t_java.framebuffer) {
        // The frame this call ends really is this pass's frame: sharpen it into
        // the window the application is about to swap.
        t_presenting = true;
        DrawState saved;
        Capture(gl, saved);
        gl.BindFramebuffer(kFramebuffer, 0);
        DrawFrame(gl, t_java.color, x, y, width, height);
        Restore(gl, saved);
        t_presenting = false;
        static bool announced = false;
        if (!announced) {
            announced = true;
            ARMBAT_LOG_INFO("Armbat", "image: sharpening the presented java frame %dx%d",
                            width, height);
        }
        adopt();
        return;
    }
    // Bound to the window itself: either the first frame of the takeover, or an
    // application that binds framebuffer zero again each frame (that bind is
    // remapped, so a frame drawn after it arrives on the branch above). Nothing
    // to sharpen this time; the window is taken over for the next one.
    adopt();
}

void Forget() {
    // No GL calls: the context these objects lived in is gone, and a delete
    // without a current context is undefined.
    g_state.target = Target{};
    g_state.program = Program{};
    t_java = Target{};
    g_state.surface = nullptr;
    g_state.current = nullptr;
    g_state.owner = std::thread::id{};
    t_version = 1;
}

void ContextCreated(void* context, int client_version) {
    // What the guest asked for is worth recording even when the pass is off:
    // the library shows it before the user decides whether to turn it on.
    NoteApi(client_version);
    const std::lock_guard<std::mutex> lock(g_context_mutex);
    ++g_contexts;
    for (ContextEntry& entry : g_context_versions) {
        if (entry.context == nullptr) {
            entry.context = context;
            entry.version = client_version;
            return;
        }
    }
    // More contexts alive than the table holds. Dropping the record only makes
    // the pass refuse them, which is the safe side of the trade.
}

void ContextDestroyed(void* context) {
    const std::lock_guard<std::mutex> lock(g_context_mutex);
    for (ContextEntry& entry : g_context_versions) {
        if (entry.context == context) {
            entry.context = nullptr;
            entry.version = 0;
            break;
        }
    }
    if (g_contexts > 0) {
        --g_contexts;
    }
    // A second context shares the objects of the first, so the frame is only
    // gone when nothing is left that could still have it bound.
    if (g_contexts == 0) {
        Forget();
    }
}

void CurrentContext(void* context) {
    int version = 1;
    {
        const std::lock_guard<std::mutex> lock(g_context_mutex);
        for (const ContextEntry& entry : g_context_versions) {
            if (entry.context == context) {
                version = entry.version;
                break;
            }
        }
    }
    // Per thread, so that a probe context on one thread cannot switch the pass
    // off for the context another thread is presenting from.
    t_version = version;
}

void ProbeFile(const char* path) {
    std::lock_guard<std::mutex> lock(g_probe_mutex);
    g_probe_path = path != nullptr ? path : "";
    g_probe_mask = 0;
    // The answer describes this run. A previous run's file would outlive a
    // crash before the guest's first context and claim an API nobody saw.
    if (!g_probe_path.empty()) {
        std::remove(g_probe_path.c_str());
    }
}

}  // namespace armbat::image
