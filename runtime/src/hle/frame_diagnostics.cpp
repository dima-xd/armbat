#include "armbat/frame_diagnostics.h"

#include <dlfcn.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "armbat/log.h"

namespace armbat {
namespace {

constexpr unsigned kGlVendor = 0x1f00;
constexpr unsigned kGlRenderer = 0x1f01;
constexpr unsigned kGlVersion = 0x1f02;
constexpr unsigned kGlShadingLanguageVersion = 0x8b8c;
constexpr unsigned kGlFramebufferBinding = 0x8ca6;
constexpr unsigned kGlReadFramebuffer = 0x8ca8;
constexpr unsigned kGlReadFramebufferBinding = 0x8caa;
constexpr unsigned kGlViewport = 0x0ba2;
constexpr unsigned kGlScissorBox = 0x0c10;
constexpr unsigned kGlColorWritemask = 0x0c23;
constexpr unsigned kGlDepthWritemask = 0x0b72;
constexpr unsigned kGlReadBuffer = 0x0c02;
constexpr unsigned kGlDrawBuffer0 = 0x8825;
constexpr unsigned kGlActiveTexture = 0x84e0;
constexpr unsigned kGlTextureBinding2D = 0x8069;
constexpr unsigned kGlTextureBindingCubeMap = 0x8514;
constexpr unsigned kGlArrayBufferBinding = 0x8894;
constexpr unsigned kGlElementArrayBufferBinding = 0x8895;
constexpr unsigned kGlCurrentProgram = 0x8b8d;
constexpr unsigned kGlPixelPackBuffer = 0x88eb;
constexpr unsigned kGlPixelPackBufferBinding = 0x88ed;
constexpr unsigned kGlPackAlignment = 0x0d05;
constexpr unsigned kGlPackRowLength = 0x0d02;
constexpr unsigned kGlPackSkipPixels = 0x0d04;
constexpr unsigned kGlPackSkipRows = 0x0d03;
constexpr unsigned kGlBlend = 0x0be2;
constexpr unsigned kGlCullFace = 0x0b44;
constexpr unsigned kGlDepthTest = 0x0b71;
constexpr unsigned kGlDither = 0x0bd0;
constexpr unsigned kGlPolygonOffsetFill = 0x8037;
constexpr unsigned kGlSampleAlphaToCoverage = 0x809e;
constexpr unsigned kGlSampleCoverage = 0x80a0;
constexpr unsigned kGlScissorTest = 0x0c11;
constexpr unsigned kGlStencilTest = 0x0b90;
constexpr unsigned kGlBlendSrcRgb = 0x80c9;
constexpr unsigned kGlBlendDstRgb = 0x80c8;
constexpr unsigned kGlBlendSrcAlpha = 0x80cb;
constexpr unsigned kGlBlendDstAlpha = 0x80ca;
constexpr unsigned kGlBlendEquationRgb = 0x8009;
constexpr unsigned kGlBlendEquationAlpha = 0x883d;
constexpr unsigned kGlDepthFunc = 0x0b74;
constexpr unsigned kGlCullFaceMode = 0x0b45;
constexpr unsigned kGlFrontFace = 0x0b46;
constexpr unsigned kGlStencilFunc = 0x0b92;
constexpr unsigned kGlStencilRef = 0x0b97;
constexpr unsigned kGlStencilValueMask = 0x0b93;
constexpr unsigned kGlStencilWritemask = 0x0b98;
constexpr unsigned kGlStencilBackWritemask = 0x8ca3;
constexpr unsigned kGlFramebuffer = 0x8d40;
constexpr unsigned kGlColorAttachment0 = 0x8ce0;
constexpr unsigned kGlBack = 0x0405;
constexpr unsigned kGlRgba = 0x1908;
constexpr unsigned kGlUnsignedByte = 0x1401;
constexpr unsigned kGlFramebufferComplete = 0x8cd5;

constexpr unsigned kEglSuccess = 0x3000;
constexpr int kEglVendor = 0x3053;
constexpr int kEglVersion = 0x3054;
constexpr int kEglClientApis = 0x308d;
constexpr int kEglWidth = 0x3057;
constexpr int kEglHeight = 0x3056;
constexpr int kEglConfigId = 0x3028;
constexpr int kEglRenderBuffer = 0x3086;
constexpr int kEglSwapBehavior = 0x3093;
constexpr int kEglContextClientVersion = 0x3098;
constexpr int kEglDraw = 0x3059;
constexpr int kEglRead = 0x305a;
constexpr int kEglRedSize = 0x3024;
constexpr int kEglGreenSize = 0x3023;
constexpr int kEglBlueSize = 0x3022;
constexpr int kEglAlphaSize = 0x3021;
constexpr int kEglDepthSize = 0x3025;
constexpr int kEglStencilSize = 0x3026;
constexpr int kEglSamples = 0x3031;
constexpr int kEglSampleBuffers = 0x3032;
constexpr int kEglConfigCaveat = 0x3027;

constexpr std::uint64_t kMaxReadBytes = 64ull * 1024 * 1024;
constexpr std::size_t kMaxHeldEglErrors = 8;
constexpr std::size_t kSamplePoints = 9;

thread_local std::array<unsigned, kMaxHeldEglErrors> t_egl_errors{};
thread_local std::size_t t_egl_error_count = 0;
thread_local std::vector<unsigned char> t_pixels;
std::atomic<unsigned long long> g_frame_counter{0};
std::atomic<unsigned long long> g_call_error_counter{0};

void* ModernGlSymbol(const char* name) {
    static void* es3 = ::dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
    static void* es2 = ::dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    if (es3 != nullptr) {
        if (void* symbol = ::dlsym(es3, name)) {
            return symbol;
        }
    }
    if (es2 != nullptr) {
        return ::dlsym(es2, name);
    }
    return nullptr;
}

void* LegacyGlSymbol(const char* name) {
    static void* library = ::dlopen("libGLESv1_CM.so", RTLD_NOW | RTLD_LOCAL);
    return library != nullptr ? ::dlsym(library, name) : nullptr;
}

void* EglSymbol(const char* name) {
    static void* library = ::dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    return library != nullptr ? ::dlsym(library, name) : nullptr;
}

struct GlApi {
    const char* (*GetString)(unsigned) = nullptr;
    void (*GetIntegerv)(unsigned, int*) = nullptr;
    void (*GetBooleanv)(unsigned, unsigned char*) = nullptr;
    unsigned char (*IsEnabled)(unsigned) = nullptr;
    unsigned (*GetError)() = nullptr;
    void (*ReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
    void (*PixelStorei)(unsigned, int) = nullptr;
    int (*CheckFramebufferStatus)(unsigned) = nullptr;
    void (*BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (*BindBuffer)(unsigned, unsigned) = nullptr;
    void (*ReadBuffer)(unsigned) = nullptr;
    bool legacy = false;
    bool modern = false;
    bool es3 = false;
    bool ok = false;
};

template <typename Function>
Function ModernFunction(const char* name) {
    return reinterpret_cast<Function>(ModernGlSymbol(name));
}

GlApi LoadGl(bool legacy) {
    GlApi api;
    auto symbol = [legacy](const char* name) {
        return legacy ? LegacyGlSymbol(name) : ModernGlSymbol(name);
    };
    api.GetString = reinterpret_cast<decltype(api.GetString)>(symbol("glGetString"));
    api.GetIntegerv = reinterpret_cast<decltype(api.GetIntegerv)>(symbol("glGetIntegerv"));
    api.GetBooleanv = reinterpret_cast<decltype(api.GetBooleanv)>(symbol("glGetBooleanv"));
    api.IsEnabled = reinterpret_cast<decltype(api.IsEnabled)>(symbol("glIsEnabled"));
    api.GetError = reinterpret_cast<decltype(api.GetError)>(symbol("glGetError"));
    api.ReadPixels = reinterpret_cast<decltype(api.ReadPixels)>(symbol("glReadPixels"));
    api.PixelStorei = reinterpret_cast<decltype(api.PixelStorei)>(symbol("glPixelStorei"));
    api.legacy = legacy;
    api.modern = !legacy;
    if (!legacy) {
        api.CheckFramebufferStatus =
            ModernFunction<decltype(api.CheckFramebufferStatus)>("glCheckFramebufferStatus");
        api.BindFramebuffer =
            ModernFunction<decltype(api.BindFramebuffer)>("glBindFramebuffer");
        api.BindBuffer = ModernFunction<decltype(api.BindBuffer)>("glBindBuffer");
        api.ReadBuffer = ModernFunction<decltype(api.ReadBuffer)>("glReadBuffer");
    }
    api.ok = api.GetString != nullptr && api.GetIntegerv != nullptr &&
             api.GetBooleanv != nullptr && api.IsEnabled != nullptr &&
             api.GetError != nullptr && api.ReadPixels != nullptr &&
             api.PixelStorei != nullptr;
    return api;
}

struct EglApi {
    void* (*GetCurrentDisplay)() = nullptr;
    void* (*GetCurrentContext)() = nullptr;
    void* (*GetCurrentSurface)(int) = nullptr;
    const char* (*QueryString)(void*, int) = nullptr;
    int (*QuerySurface)(void*, void*, int, int*) = nullptr;
    int (*QueryContext)(void*, void*, int, int*) = nullptr;
    int (*GetConfigs)(void*, void**, int, int*) = nullptr;
    int (*GetConfigAttrib)(void*, void*, int, int*) = nullptr;
    unsigned (*GetError)() = nullptr;
    bool ok = false;
};

const EglApi& Egl() {
    static const EglApi api = [] {
        EglApi egl;
        auto load = [](const char* name) { return EglSymbol(name); };
        egl.GetCurrentDisplay =
            reinterpret_cast<decltype(egl.GetCurrentDisplay)>(load("eglGetCurrentDisplay"));
        egl.GetCurrentContext =
            reinterpret_cast<decltype(egl.GetCurrentContext)>(load("eglGetCurrentContext"));
        egl.GetCurrentSurface =
            reinterpret_cast<decltype(egl.GetCurrentSurface)>(load("eglGetCurrentSurface"));
        egl.QueryString =
            reinterpret_cast<decltype(egl.QueryString)>(load("eglQueryString"));
        egl.QuerySurface =
            reinterpret_cast<decltype(egl.QuerySurface)>(load("eglQuerySurface"));
        egl.QueryContext =
            reinterpret_cast<decltype(egl.QueryContext)>(load("eglQueryContext"));
        egl.GetConfigs = reinterpret_cast<decltype(egl.GetConfigs)>(load("eglGetConfigs"));
        egl.GetConfigAttrib =
            reinterpret_cast<decltype(egl.GetConfigAttrib)>(load("eglGetConfigAttrib"));
        egl.GetError = reinterpret_cast<decltype(egl.GetError)>(load("eglGetError"));
        egl.ok = egl.GetCurrentDisplay != nullptr && egl.GetCurrentContext != nullptr &&
                 egl.GetCurrentSurface != nullptr && egl.QuerySurface != nullptr &&
                 egl.GetError != nullptr;
        return egl;
    }();
    return api;
}

bool Enabled() {
    static const bool enabled = [] {
        char value[PROP_VALUE_MAX] = {};
        return ::__system_property_get("debug.armbat.glframe", value) > 0 &&
               std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

void HoldEglError(unsigned error) {
    if (error == 0 || error == kEglSuccess || t_egl_error_count >= kMaxHeldEglErrors) {
        return;
    }
    t_egl_errors[t_egl_error_count++] = error;
}

std::string Text(const char* value) {
    return value != nullptr ? std::string(value) : std::string("-");
}

void AppendError(std::string& errors, const char* stage, unsigned code) {
    char part[80];
    std::snprintf(part, sizeof(part), "%s%s=0x%04x", errors.empty() ? "" : ",", stage, code);
    errors += part;
}

void AddAlert(std::string& alerts, const char* text) {
    if (!alerts.empty()) {
        alerts += ',';
    }
    alerts += text;
}

unsigned ReadGlErrors(const GlApi& gl, const char* stage, std::string& errors) {
    if (gl.GetError == nullptr) {
        return 0;
    }
    unsigned first = 0;
    for (int i = 0; i < 8; ++i) {
        const unsigned error = gl.GetError();
        if (error == 0) {
            break;
        }
        if (first == 0) {
            first = error;
        }
        AppendError(errors, stage, error);
    }
    return first;
}

void ReadEglErrors(const EglApi& egl, const char* stage, std::string& errors) {
    if (egl.GetError == nullptr) {
        return;
    }
    for (int i = 0; i < 8; ++i) {
        const unsigned error = egl.GetError();
        if (error == 0 || error == kEglSuccess) {
            break;
        }
        AppendError(errors, stage, error);
    }
}

struct GlState {
    bool legacy = false;
    bool es3 = false;
    std::string vendor;
    std::string renderer;
    std::string version;
    std::string glsl;
    int viewport[4] = {0, 0, 0, 0};
    int scissor[4] = {0, 0, 0, 0};
    unsigned color_mask[4] = {0, 0, 0, 0};
    unsigned depth_mask = 0;
    int draw_fb = 0;
    int read_fb = 0;
    int read_buffer = 0;
    int draw_buffer = 0;
    int program = 0;
    int active_texture = 0;
    unsigned texture_2d = 0;
    unsigned texture_cube = 0;
    unsigned array_buffer = 0;
    unsigned element_buffer = 0;
    int pack_alignment = 4;
    int pack_row_length = 0;
    int pack_skip_pixels = 0;
    int pack_skip_rows = 0;
    unsigned pack_buffer = 0;
    bool blend = false;
    bool cull = false;
    bool depth = false;
    bool dither = false;
    bool polygon_offset = false;
    bool sample_alpha = false;
    bool sample_coverage = false;
    bool scissor_test = false;
    bool stencil_test = false;
    int blend_src_rgb = 0;
    int blend_dst_rgb = 0;
    int blend_src_alpha = 0;
    int blend_dst_alpha = 0;
    int blend_eq_rgb = 0;
    int blend_eq_alpha = 0;
    int depth_func = 0;
    int cull_mode = 0;
    int front_face = 0;
    int stencil_func = 0;
    int stencil_ref = 0;
    int stencil_value_mask = 0;
    int stencil_writemask = 0;
    int stencil_back_writemask = 0;
    int fbo_status = 0;
};

void CollectGlState(const GlApi& gl, bool es3, GlState& state, std::string& errors) {
    const auto integer = [&gl](unsigned pname, int fallback = 0) {
        int value = fallback;
        if (gl.GetIntegerv != nullptr) {
            gl.GetIntegerv(pname, &value);
        }
        return value;
    };
    const auto integer4 = [&gl](unsigned pname, int (&out)[4]) {
        out[0] = out[1] = out[2] = out[3] = 0;
        if (gl.GetIntegerv != nullptr) {
            gl.GetIntegerv(pname, out);
        }
    };
    const auto boolean4 = [&gl](unsigned pname, unsigned (&out)[4]) {
        out[0] = out[1] = out[2] = out[3] = 0;
        unsigned char values[4] = {};
        if (gl.GetBooleanv != nullptr) {
            gl.GetBooleanv(pname, values);
        }
        for (int i = 0; i < 4; ++i) {
            out[i] = values[i] != 0 ? 1u : 0u;
        }
    };
    const auto boolean = [&gl](unsigned pname) {
        unsigned char value = 0;
        if (gl.GetBooleanv != nullptr) {
            gl.GetBooleanv(pname, &value);
        }
        return value != 0 ? 1u : 0u;
    };
    const auto enabled = [&gl](unsigned cap) {
        return gl.IsEnabled != nullptr && gl.IsEnabled(cap) != 0;
    };

    state.legacy = gl.legacy;
    state.es3 = es3;
    state.vendor = Text(gl.GetString(kGlVendor));
    state.renderer = Text(gl.GetString(kGlRenderer));
    state.version = Text(gl.GetString(kGlVersion));
    if (!gl.legacy) {
        state.glsl = Text(gl.GetString(kGlShadingLanguageVersion));
    }
    integer4(kGlViewport, state.viewport);
    integer4(kGlScissorBox, state.scissor);
    boolean4(kGlColorWritemask, state.color_mask);
    state.depth_mask = boolean(kGlDepthWritemask);
    state.blend = enabled(kGlBlend);
    state.cull = enabled(kGlCullFace);
    state.depth = enabled(kGlDepthTest);
    state.dither = enabled(kGlDither);
    state.polygon_offset = enabled(kGlPolygonOffsetFill);
    state.scissor_test = enabled(kGlScissorTest);
    state.stencil_test = enabled(kGlStencilTest);
    if (!gl.legacy) {
        state.sample_alpha = enabled(kGlSampleAlphaToCoverage);
        state.sample_coverage = enabled(kGlSampleCoverage);
    }
    state.pack_alignment = integer(kGlPackAlignment, 4);
    if (!gl.legacy) {
        state.draw_fb = integer(kGlFramebufferBinding);
        state.read_fb = es3 ? integer(kGlReadFramebufferBinding) : state.draw_fb;
        state.program = integer(kGlCurrentProgram);
        state.active_texture = integer(kGlActiveTexture);
        state.texture_2d = static_cast<unsigned>(integer(kGlTextureBinding2D));
        state.texture_cube = static_cast<unsigned>(integer(kGlTextureBindingCubeMap));
        state.array_buffer = static_cast<unsigned>(integer(kGlArrayBufferBinding));
        state.element_buffer = static_cast<unsigned>(integer(kGlElementArrayBufferBinding));
        state.blend_src_rgb = integer(kGlBlendSrcRgb);
        state.blend_dst_rgb = integer(kGlBlendDstRgb);
        state.blend_src_alpha = integer(kGlBlendSrcAlpha);
        state.blend_dst_alpha = integer(kGlBlendDstAlpha);
        state.blend_eq_rgb = integer(kGlBlendEquationRgb);
        state.blend_eq_alpha = integer(kGlBlendEquationAlpha);
        state.depth_func = integer(kGlDepthFunc);
        state.cull_mode = integer(kGlCullFaceMode);
        state.front_face = integer(kGlFrontFace);
        state.stencil_func = integer(kGlStencilFunc);
        state.stencil_ref = integer(kGlStencilRef);
        state.stencil_value_mask = integer(kGlStencilValueMask);
        state.stencil_writemask = integer(kGlStencilWritemask);
        state.stencil_back_writemask = integer(kGlStencilBackWritemask);
        if (es3) {
            state.read_buffer = integer(kGlReadBuffer);
            state.draw_buffer = integer(kGlDrawBuffer0);
            state.pack_row_length = integer(kGlPackRowLength);
            state.pack_skip_pixels = integer(kGlPackSkipPixels);
            state.pack_skip_rows = integer(kGlPackSkipRows);
            state.pack_buffer = static_cast<unsigned>(integer(kGlPixelPackBufferBinding));
        }
        if (state.draw_fb != 0 && gl.CheckFramebufferStatus != nullptr) {
            state.fbo_status = gl.CheckFramebufferStatus(kGlFramebuffer);
        }
    }
    ReadGlErrors(gl, "state", errors);
}

struct SamplePoint {
    int x = 0;
    int y = 0;
    unsigned char r = 0;
    unsigned char g = 0;
    unsigned char b = 0;
    unsigned char a = 0;
};

struct TargetStats {
    bool attempted = false;
    bool ok = false;
    const char* note = nullptr;
    unsigned error = 0;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    std::uint64_t pixels = 0;
    std::uint64_t nonzero = 0;
    std::uint64_t nonzero_rgb = 0;
    std::uint64_t rgb_zero = 0;
    std::uint64_t opaque = 0;
    std::uint64_t transparent = 0;
    std::uint64_t sum[4] = {0, 0, 0, 0};
    unsigned char min[4] = {255, 255, 255, 255};
    unsigned char max[4] = {0, 0, 0, 0};
    bool has_rgb = false;
    int min_x = 0;
    int min_y = 0;
    int max_x = 0;
    int max_y = 0;
    std::uint64_t hash = 1469598103934665603ull;
    std::array<SamplePoint, kSamplePoints> samples{};
    std::size_t sample_count = 0;
};

int SampleCoordinate(int size, int index) {
    if (index <= 0) {
        return 0;
    }
    if (index == 1) {
        return size / 2;
    }
    return size - 1;
}

TargetStats AnalyzePixels(const unsigned char* data, int x, int y, int width, int height) {
    TargetStats stats;
    stats.attempted = true;
    stats.ok = true;
    stats.x = x;
    stats.y = y;
    stats.width = width;
    stats.height = height;
    stats.pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    for (int py = 0; py < height; ++py) {
        const unsigned char* row =
            data + static_cast<std::size_t>(py) * static_cast<std::size_t>(width) * 4;
        for (int px = 0; px < width; ++px) {
            const unsigned char* p = row + static_cast<std::size_t>(px) * 4;
            const unsigned r = p[0];
            const unsigned g = p[1];
            const unsigned b = p[2];
            const unsigned a = p[3];
            if ((r | g | b | a) != 0) {
                ++stats.nonzero;
            }
            if ((r | g | b) != 0) {
                ++stats.nonzero_rgb;
                const int ax = x + px;
                const int ay = y + py;
                if (!stats.has_rgb) {
                    stats.has_rgb = true;
                    stats.min_x = stats.max_x = ax;
                    stats.min_y = stats.max_y = ay;
                } else {
                    stats.min_x = std::min(stats.min_x, ax);
                    stats.min_y = std::min(stats.min_y, ay);
                    stats.max_x = std::max(stats.max_x, ax);
                    stats.max_y = std::max(stats.max_y, ay);
                }
            } else {
                ++stats.rgb_zero;
            }
            if (a == 255) {
                ++stats.opaque;
            } else if (a == 0) {
                ++stats.transparent;
            }
            stats.sum[0] += r;
            stats.sum[1] += g;
            stats.sum[2] += b;
            stats.sum[3] += a;
            const unsigned char values[4] = {
                static_cast<unsigned char>(r), static_cast<unsigned char>(g),
                static_cast<unsigned char>(b), static_cast<unsigned char>(a),
            };
            for (int c = 0; c < 4; ++c) {
                stats.min[c] = std::min(stats.min[c], values[c]);
                stats.max[c] = std::max(stats.max[c], values[c]);
            }
            const std::uint32_t word = static_cast<std::uint32_t>(p[0]) |
                                       (static_cast<std::uint32_t>(p[1]) << 8) |
                                       (static_cast<std::uint32_t>(p[2]) << 16) |
                                       (static_cast<std::uint32_t>(p[3]) << 24);
            stats.hash = (stats.hash ^ word) * 1099511628211ull;
        }
    }
    for (int sy = 0; sy < 3; ++sy) {
        const int py = SampleCoordinate(height, sy);
        for (int sx = 0; sx < 3; ++sx) {
            const int px = SampleCoordinate(width, sx);
            const unsigned char* p =
                data +
                (static_cast<std::size_t>(py) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(px)) *
                    4;
            SamplePoint& sample = stats.samples[stats.sample_count++];
            sample.x = x + px;
            sample.y = y + py;
            sample.r = p[0];
            sample.g = p[1];
            sample.b = p[2];
            sample.a = p[3];
        }
    }
    return stats;
}

struct ReadContext {
    const GlApi* gl = nullptr;
    bool es3 = false;
    unsigned original_read_fb = 0;
    std::string* errors = nullptr;
    std::vector<unsigned char>* buffer = nullptr;
};

TargetStats ReadTarget(ReadContext& ctx, unsigned framebuffer, int x, int y, int width,
                       int height) {
    TargetStats stats;
    stats.attempted = true;
    stats.x = x;
    stats.y = y;
    stats.width = width;
    stats.height = height;
    if (width <= 0 || height <= 0) {
        stats.note = "zero-size";
        return stats;
    }
    const std::uint64_t bytes = static_cast<std::uint64_t>(width) *
                                static_cast<std::uint64_t>(height) * 4ull;
    if (bytes > kMaxReadBytes) {
        stats.note = "oversize";
        return stats;
    }
    if (ctx.gl->ReadPixels == nullptr) {
        stats.note = "no-readpixels";
        return stats;
    }
    ctx.buffer->resize(static_cast<std::size_t>(bytes));
    const GlApi& gl = *ctx.gl;
    const unsigned read_target = ctx.es3 ? kGlReadFramebuffer : kGlFramebuffer;
    if (gl.BindFramebuffer != nullptr && gl.modern &&
        framebuffer != ctx.original_read_fb) {
        gl.BindFramebuffer(read_target, framebuffer);
    }
    int saved_read_buffer = 0;
    bool changed_read_buffer = false;
    if (ctx.es3 && gl.ReadBuffer != nullptr) {
        gl.GetIntegerv(kGlReadBuffer, &saved_read_buffer);
        const unsigned wanted = framebuffer == 0 ? kGlBack : kGlColorAttachment0;
        if (static_cast<unsigned>(saved_read_buffer) != wanted) {
            gl.ReadBuffer(wanted);
            changed_read_buffer = true;
        }
    }
    ReadGlErrors(gl, "read_setup", *ctx.errors);
    gl.ReadPixels(x, y, width, height, kGlRgba, kGlUnsignedByte, ctx.buffer->data());
    const unsigned read_error = ReadGlErrors(gl, "read", *ctx.errors);
    if (changed_read_buffer && gl.ReadBuffer != nullptr) {
        gl.ReadBuffer(static_cast<unsigned>(saved_read_buffer));
    }
    if (gl.BindFramebuffer != nullptr && gl.modern &&
        framebuffer != ctx.original_read_fb) {
        gl.BindFramebuffer(read_target, ctx.original_read_fb);
    }
    ReadGlErrors(gl, "read_restore", *ctx.errors);
    if (read_error != 0) {
        stats.error = read_error;
        stats.note = "gl-error";
        return stats;
    }
    return AnalyzePixels(ctx.buffer->data(), x, y, width, height);
}

std::string StatsAlerts(const TargetStats& stats) {
    if (!stats.ok) {
        return "read-failed";
    }
    std::string alerts;
    if (stats.nonzero == 0) {
        AddAlert(alerts, "all-zero");
    }
    if (stats.nonzero_rgb == 0) {
        AddAlert(alerts, "black-rgb");
    }
    if (stats.pixels > 0 && stats.transparent == stats.pixels) {
        AddAlert(alerts, "alpha-zero");
    }
    if (stats.pixels > 0 && stats.min[0] == stats.max[0] &&
        stats.min[1] == stats.max[1] && stats.min[2] == stats.max[2] &&
        stats.min[3] == stats.max[3]) {
        AddAlert(alerts, "uniform");
    }
    return alerts.empty() ? std::string("none") : alerts;
}

void LogTarget(unsigned long long frame, const char* label, unsigned framebuffer,
               const TargetStats& stats) {
    if (!stats.attempted) {
        return;
    }
    if (!stats.ok) {
        if (stats.error != 0) {
            ARMBAT_LOG_WARN(
                "Armbat",
                "glframe #%llu %s: fb=%u region=%d,%d %dx%d read_failed=%s gl_error=0x%04x",
                frame, label, framebuffer, stats.x, stats.y, stats.width, stats.height,
                stats.note != nullptr ? stats.note : "failed", stats.error);
        } else {
            ARMBAT_LOG_WARN(
                "Armbat",
                "glframe #%llu %s: fb=%u region=%d,%d %dx%d read_failed=%s",
                frame, label, framebuffer, stats.x, stats.y, stats.width, stats.height,
                stats.note != nullptr ? stats.note : "failed");
        }
        return;
    }
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu %s: fb=%u region=%d,%d %dx%d pixels=%llu nonzero=%llu "
        "nonzero_rgb=%llu rgb_zero=%llu opaque=%llu transparent=%llu",
        frame, label, framebuffer, stats.x, stats.y, stats.width, stats.height,
        static_cast<unsigned long long>(stats.pixels),
        static_cast<unsigned long long>(stats.nonzero),
        static_cast<unsigned long long>(stats.nonzero_rgb),
        static_cast<unsigned long long>(stats.rgb_zero),
        static_cast<unsigned long long>(stats.opaque),
        static_cast<unsigned long long>(stats.transparent));
    char bbox[64];
    if (stats.has_rgb) {
        std::snprintf(bbox, sizeof(bbox), "(%d,%d)-(%d,%d)", stats.min_x, stats.min_y,
                      stats.max_x, stats.max_y);
    } else {
        std::snprintf(bbox, sizeof(bbox), "none");
    }
    const double count = static_cast<double>(stats.pixels);
    const std::string alerts = StatsAlerts(stats);
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu %s stats: mean_rgba=%.2f/%.2f/%.2f/%.2f min_rgba=%u/%u/%u/%u "
        "max_rgba=%u/%u/%u/%u bbox=%s hash=0x%016llx alerts=%s",
        frame, label, static_cast<double>(stats.sum[0]) / count,
        static_cast<double>(stats.sum[1]) / count,
        static_cast<double>(stats.sum[2]) / count,
        static_cast<double>(stats.sum[3]) / count, static_cast<unsigned>(stats.min[0]),
        static_cast<unsigned>(stats.min[1]), static_cast<unsigned>(stats.min[2]),
        static_cast<unsigned>(stats.min[3]), static_cast<unsigned>(stats.max[0]),
        static_cast<unsigned>(stats.max[1]), static_cast<unsigned>(stats.max[2]),
        static_cast<unsigned>(stats.max[3]), bbox,
        static_cast<unsigned long long>(stats.hash), alerts.c_str());
    char samples[640];
    std::size_t used = 0;
    for (std::size_t i = 0; i < stats.sample_count && i < kSamplePoints; ++i) {
        const SamplePoint& s = stats.samples[i];
        const int written = std::snprintf(
            samples + used, sizeof(samples) - used, "%s(%d,%d)=%02x%02x%02x%02x",
            i == 0 ? "" : " ", s.x, s.y, static_cast<unsigned>(s.r),
            static_cast<unsigned>(s.g), static_cast<unsigned>(s.b),
            static_cast<unsigned>(s.a));
        if (written <= 0 || static_cast<std::size_t>(written) >= sizeof(samples) - used) {
            break;
        }
        used += static_cast<std::size_t>(written);
    }
    ARMBAT_LOG_INFO("Armbat", "glframe #%llu %s samples: %s", frame, label, samples);
}

std::string FboStatusText(const GlState& state) {
    if (state.draw_fb == 0) {
        return "window";
    }
    if (state.fbo_status == static_cast<int>(kGlFramebufferComplete)) {
        return "complete";
    }
    char text[48];
    std::snprintf(text, sizeof(text), "0x%04x", static_cast<unsigned>(state.fbo_status));
    return text;
}

}  // namespace

namespace frame {

bool HleTraceEnabled() {
    return Enabled();
}

void ObserveGraphicsCall(const char* name, const std::uint32_t* args, std::size_t count,
                         std::uint32_t result) {
    if (name == nullptr || !Enabled()) {
        return;
    }
    const bool egl_call = std::strncmp(name, "egl", 3) == 0;
    unsigned error = 0;
    if (egl_call) {
        const EglApi& egl = Egl();
        if (egl.GetError == nullptr) {
            return;
        }
        error = egl.GetError();
        if (error == 0 || error == kEglSuccess) {
            return;
        }
        HoldEglError(error);
    } else {
        const EglApi& egl = Egl();
        if (egl.GetCurrentContext == nullptr || egl.GetCurrentContext() == nullptr) {
            return;
        }
        static const auto get_error =
            reinterpret_cast<unsigned (*)()>(ModernGlSymbol("glGetError"));
        if (get_error == nullptr) {
            return;
        }
        error = get_error();
        if (error == 0) {
            return;
        }
        QueueHostGlError(error);
    }
    std::uint32_t values[8] = {};
    const std::size_t limit = count < 8 ? count : 8;
    if (args != nullptr) {
        for (std::size_t i = 0; i < limit; ++i) {
            values[i] = args[i];
        }
    }
    const unsigned long long number =
        g_call_error_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    const unsigned long long frame = g_frame_counter.load(std::memory_order_relaxed);
    ARMBAT_LOG_WARN(
        "Armbat",
        "glframe call-error #%llu frame=%llu call=%s "
        "args=[%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x] ret=0x%08x error=0x%04x",
        number, frame, name, static_cast<unsigned>(values[0]),
        static_cast<unsigned>(values[1]), static_cast<unsigned>(values[2]),
        static_cast<unsigned>(values[3]), static_cast<unsigned>(values[4]),
        static_cast<unsigned>(values[5]), static_cast<unsigned>(values[6]),
        static_cast<unsigned>(values[7]), static_cast<unsigned>(result),
        static_cast<unsigned>(error));
}

unsigned TakeEglError() {
    if (t_egl_error_count == 0) {
        return 0;
    }
    const unsigned error = t_egl_errors[0];
    for (std::size_t i = 1; i < t_egl_error_count; ++i) {
        t_egl_errors[i - 1] = t_egl_errors[i];
    }
    --t_egl_error_count;
    return error;
}

void ProbeFrame(const char* boundary) {
    if (!Enabled()) {
        return;
    }
    const EglApi& egl = Egl();
    if (!egl.ok) {
        ARMBAT_LOG_WARN("Armbat", "glframe %s skipped: EGL unavailable", boundary);
        return;
    }
    unsigned guest_egl_error = egl.GetError();
    if (guest_egl_error == kEglSuccess) {
        guest_egl_error = 0;
    }
    HoldEglError(guest_egl_error);
    void* const display = egl.GetCurrentDisplay();
    void* const context = egl.GetCurrentContext();
    void* const draw_surface = egl.GetCurrentSurface(kEglDraw);
    void* const read_surface = egl.GetCurrentSurface(kEglRead);
    void* const surface = draw_surface != nullptr ? draw_surface : read_surface;
    const unsigned long long frame =
        g_frame_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    if (display == nullptr || context == nullptr || surface == nullptr) {
        ARMBAT_LOG_WARN(
            "Armbat",
            "glframe #%llu %s skipped: display=%p context=%p surface=%p",
            frame, boundary, display, context, surface);
        return;
    }
    int client_version = 0;
    if (egl.QueryContext != nullptr) {
        egl.QueryContext(display, context, kEglContextClientVersion, &client_version);
    }
    bool legacy = client_version == 1;
    GlApi gl = LoadGl(legacy);
    if (!gl.ok) {
        ARMBAT_LOG_WARN("Armbat", "glframe #%llu %s skipped: GL unavailable", frame,
                        boundary);
        return;
    }
    std::string initial_version = Text(gl.GetString(kGlVersion));
    const bool modern_version =
        initial_version.rfind("OpenGL ES 2", 0) == 0 ||
        initial_version.rfind("OpenGL ES 3", 0) == 0;
    const bool legacy_version =
        initial_version.rfind("OpenGL ES 1", 0) == 0 ||
        initial_version.rfind("OpenGL ES-CM 1", 0) == 0 ||
        initial_version.rfind("OpenGL ES-CL 1", 0) == 0;
    const bool want_legacy =
        client_version == 1 || (client_version == 0 && !modern_version) ||
        (legacy_version && !modern_version);
    if (want_legacy != legacy) {
        legacy = want_legacy;
        gl = LoadGl(legacy);
        if (!gl.ok) {
            ARMBAT_LOG_WARN("Armbat", "glframe #%llu %s skipped: GL unavailable", frame,
                            boundary);
            return;
        }
        initial_version = Text(gl.GetString(kGlVersion));
    }
    const unsigned guest_gl_error = gl.GetError();
    QueueHostGlError(guest_gl_error);
    if (initial_version.empty()) {
        ARMBAT_LOG_WARN("Armbat", "glframe #%llu %s skipped: unknown GL version", frame,
                        boundary);
        return;
    }
    const bool es3 =
        !legacy && (client_version >= 3 ||
                    initial_version.rfind("OpenGL ES 3", 0) == 0);
    gl.es3 = es3;

    std::string egl_errors;
    std::string gl_errors;
    GlState state;
    CollectGlState(gl, es3, state, gl_errors);

    const std::string egl_vendor =
        egl.QueryString != nullptr ? Text(egl.QueryString(display, kEglVendor)) : "-";
    const std::string egl_version =
        egl.QueryString != nullptr ? Text(egl.QueryString(display, kEglVersion)) : "-";
    const std::string egl_apis =
        egl.QueryString != nullptr ? Text(egl.QueryString(display, kEglClientApis)) : "-";
    int surface_width = 0;
    int surface_height = 0;
    int config_id = 0;
    int render_buffer = 0;
    int swap_behavior = 0;
    egl.QuerySurface(display, surface, kEglWidth, &surface_width);
    egl.QuerySurface(display, surface, kEglHeight, &surface_height);
    egl.QuerySurface(display, surface, kEglConfigId, &config_id);
    egl.QuerySurface(display, surface, kEglRenderBuffer, &render_buffer);
    egl.QuerySurface(display, surface, kEglSwapBehavior, &swap_behavior);

    int cfg_red = 0;
    int cfg_green = 0;
    int cfg_blue = 0;
    int cfg_alpha = 0;
    int cfg_depth = 0;
    int cfg_stencil = 0;
    int cfg_samples = 0;
    int cfg_sample_buffers = 0;
    int cfg_caveat = 0;
    if (config_id > 0 && egl.GetConfigs != nullptr && egl.GetConfigAttrib != nullptr) {
        int count = 0;
        if (egl.GetConfigs(display, nullptr, 0, &count) != 0 && count > 0 && count <= 4096) {
            std::vector<void*> configs(static_cast<std::size_t>(count), nullptr);
            int returned = 0;
            if (egl.GetConfigs(display, configs.data(), count, &returned) != 0) {
                for (int i = 0; i < returned && i < count; ++i) {
                    int id = 0;
                    if (egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                            kEglConfigId, &id) == 0 ||
                        id != config_id) {
                        continue;
                    }
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglRedSize, &cfg_red);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglGreenSize, &cfg_green);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglBlueSize, &cfg_blue);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglAlphaSize, &cfg_alpha);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglDepthSize, &cfg_depth);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglStencilSize, &cfg_stencil);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglSamples, &cfg_samples);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglSampleBuffers, &cfg_sample_buffers);
                    egl.GetConfigAttrib(display, configs[static_cast<std::size_t>(i)],
                                        kEglConfigCaveat, &cfg_caveat);
                    break;
                }
            }
        }
    }
    ReadEglErrors(egl, "probe", egl_errors);

    int fbo_x = state.viewport[0];
    int fbo_y = state.viewport[1];
    const int fbo_width = state.viewport[2];
    const int fbo_height = state.viewport[3];
    if (fbo_x < 0) {
        fbo_x = 0;
    }
    if (fbo_y < 0) {
        fbo_y = 0;
    }
    if (surface_width <= 0 || surface_height <= 0) {
        surface_width = fbo_width;
        surface_height = fbo_height;
    }

    if (gl.PixelStorei != nullptr) {
        gl.PixelStorei(kGlPackAlignment, 1);
        if (es3) {
            gl.PixelStorei(kGlPackRowLength, 0);
            gl.PixelStorei(kGlPackSkipPixels, 0);
            gl.PixelStorei(kGlPackSkipRows, 0);
        }
    }
    if (es3 && gl.BindBuffer != nullptr && state.pack_buffer != 0) {
        gl.BindBuffer(kGlPixelPackBuffer, 0);
    }
    ReadGlErrors(gl, "pack_setup", gl_errors);

    ReadContext ctx;
    ctx.gl = &gl;
    ctx.es3 = es3;
    ctx.original_read_fb =
        static_cast<unsigned>(es3 ? state.read_fb : state.draw_fb);
    ctx.errors = &gl_errors;
    ctx.buffer = &t_pixels;

    TargetStats fbo_stats;
    if (state.draw_fb != 0) {
        fbo_stats = ReadTarget(ctx, static_cast<unsigned>(state.draw_fb), fbo_x, fbo_y,
                               fbo_width, fbo_height);
    }
    TargetStats read_fbo_stats;
    if (es3 && state.read_fb != 0 && state.read_fb != state.draw_fb) {
        read_fbo_stats = ReadTarget(ctx, static_cast<unsigned>(state.read_fb), fbo_x, fbo_y,
                                    fbo_width, fbo_height);
    }
    const TargetStats window_stats =
        ReadTarget(ctx, 0, 0, 0, surface_width, surface_height);

    if (es3 && gl.BindBuffer != nullptr && state.pack_buffer != 0) {
        gl.BindBuffer(kGlPixelPackBuffer, state.pack_buffer);
    }
    if (gl.PixelStorei != nullptr) {
        if (es3) {
            gl.PixelStorei(kGlPackSkipPixels, state.pack_skip_pixels);
            gl.PixelStorei(kGlPackSkipRows, state.pack_skip_rows);
            gl.PixelStorei(kGlPackRowLength, state.pack_row_length);
        }
        gl.PixelStorei(kGlPackAlignment, state.pack_alignment);
    }
    ReadGlErrors(gl, "pack_restore", gl_errors);

    std::string alerts;
    if (state.draw_fb != 0 && state.fbo_status != static_cast<int>(kGlFramebufferComplete)) {
        char message[64];
        std::snprintf(message, sizeof(message), "fbo-incomplete:0x%04x",
                      static_cast<unsigned>(state.fbo_status));
        AddAlert(alerts, message);
    }
    if (state.viewport[2] <= 0 || state.viewport[3] <= 0) {
        AddAlert(alerts, "empty-viewport");
    }
    if (state.color_mask[0] == 0 && state.color_mask[1] == 0 &&
        state.color_mask[2] == 0 && state.color_mask[3] == 0) {
        AddAlert(alerts, "color-mask-zero");
    }
    if (guest_egl_error != 0) {
        AddAlert(alerts, "guest-egl-error");
    }
    if (guest_gl_error != 0) {
        AddAlert(alerts, "guest-gl-error");
    }
    if (!egl_errors.empty()) {
        AddAlert(alerts, "probe-egl-error");
    }
    if (!gl_errors.empty()) {
        AddAlert(alerts, "probe-gl-error");
    }
    const std::string alert_text = alerts.empty() ? std::string("none") : alerts;

    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu boundary=%s display=%p surface=%p read_surface=%p context=%p "
        "client=%d size=%dx%d guest_egl_err=0x%04x guest_gl_err=0x%04x",
        frame, boundary, display, surface, read_surface, context, client_version,
        surface_width, surface_height, guest_egl_error, guest_gl_error);
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu egl: vendor=\"%s\" version=\"%s\" apis=\"%s\" "
        "surface={config=%d render_buffer=0x%04x swap_behavior=0x%04x} "
        "config={r=%d g=%d b=%d a=%d d=%d s=%d samples=%d sample_buffers=%d caveat=0x%04x}",
        frame, egl_vendor.c_str(), egl_version.c_str(), egl_apis.c_str(), config_id,
        static_cast<unsigned>(render_buffer), static_cast<unsigned>(swap_behavior), cfg_red,
        cfg_green, cfg_blue, cfg_alpha, cfg_depth, cfg_stencil, cfg_samples,
        cfg_sample_buffers, static_cast<unsigned>(cfg_caveat));
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu gl: version=\"%s\" renderer=\"%s\" vendor=\"%s\" glsl=\"%s\"",
        frame, state.version.c_str(), state.renderer.c_str(), state.vendor.c_str(),
        state.glsl.c_str());
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu state: framebuffer_binding=%d read_framebuffer_binding=%d "
        "viewport=%d,%d %dx%d scissor_box=%d,%d %dx%d color_mask=%u%u%u%u depth_mask=%u "
        "scissor_test=%d",
        frame, state.draw_fb, state.read_fb, state.viewport[0], state.viewport[1],
        state.viewport[2], state.viewport[3], state.scissor[0], state.scissor[1],
        state.scissor[2], state.scissor[3], state.color_mask[0], state.color_mask[1],
        state.color_mask[2], state.color_mask[3], state.depth_mask,
        state.scissor_test ? 1 : 0);
    if (!state.legacy) {
        char bindings[256] = {};
        const std::string fbo_status = FboStatusText(state);
        if (state.es3) {
            std::snprintf(
                bindings, sizeof(bindings),
                "read_buffer=0x%04x draw_buffer0=0x%04x fbo_status=%s "
                "pack={align=%d row=%d skip=%d,%d buffer=%u}",
                static_cast<unsigned>(state.read_buffer),
                static_cast<unsigned>(state.draw_buffer), fbo_status.c_str(),
                state.pack_alignment, state.pack_row_length, state.pack_skip_pixels,
                state.pack_skip_rows, state.pack_buffer);
        } else {
            std::snprintf(bindings, sizeof(bindings), "fbo_status=%s pack={align=%d}",
                          fbo_status.c_str(), state.pack_alignment);
        }
        ARMBAT_LOG_INFO(
            "Armbat",
            "glframe #%llu bindings: program=%d active_texture=0x%04x texture_2d=%u "
            "texture_cube=%u array_buffer=%u element_buffer=%u %s",
            frame, state.program, static_cast<unsigned>(state.active_texture),
            state.texture_2d, state.texture_cube, state.array_buffer,
            state.element_buffer, bindings);
        ARMBAT_LOG_INFO(
            "Armbat",
            "glframe #%llu pipeline: blend=%d func=%d/%d/%d/%d eq=0x%04x/0x%04x depth=%d "
            "func=0x%04x mask=%u cull=%d mode=0x%04x front=0x%04x scissor=%d stencil=%d "
            "mask=0x%02x/0x%02x func=0x%04x ref=%d vmask=0x%02x dither=%d poly_offset=%d "
            "sample_alpha=%d sample_cov=%d",
            frame, state.blend ? 1 : 0, state.blend_src_rgb, state.blend_dst_rgb,
            state.blend_src_alpha, state.blend_dst_alpha,
            static_cast<unsigned>(state.blend_eq_rgb),
            static_cast<unsigned>(state.blend_eq_alpha), state.depth ? 1 : 0,
            static_cast<unsigned>(state.depth_func), state.depth_mask, state.cull ? 1 : 0,
            static_cast<unsigned>(state.cull_mode),
            static_cast<unsigned>(state.front_face), state.scissor_test ? 1 : 0,
            state.stencil_test ? 1 : 0,
            static_cast<unsigned>(state.stencil_writemask & 0xff),
            static_cast<unsigned>(state.stencil_back_writemask & 0xff),
            static_cast<unsigned>(state.stencil_func), state.stencil_ref,
            static_cast<unsigned>(state.stencil_value_mask & 0xff), state.dither ? 1 : 0,
            state.polygon_offset ? 1 : 0, state.sample_alpha ? 1 : 0,
            state.sample_coverage ? 1 : 0);
    } else {
        ARMBAT_LOG_INFO(
            "Armbat",
            "glframe #%llu pipeline: blend=%d depth=%d cull=%d scissor=%d stencil=%d "
            "dither=%d poly_offset=%d",
            frame, state.blend ? 1 : 0, state.depth ? 1 : 0, state.cull ? 1 : 0,
            state.scissor_test ? 1 : 0, state.stencil_test ? 1 : 0,
            state.dither ? 1 : 0, state.polygon_offset ? 1 : 0);
    }
    if (state.draw_fb == 0) {
        ARMBAT_LOG_INFO("Armbat", "glframe #%llu fbo: fb=0 same=window", frame);
    } else {
        LogTarget(frame, "fbo", static_cast<unsigned>(state.draw_fb), fbo_stats);
    }
    if (es3 && state.read_fb != 0 && state.read_fb != state.draw_fb) {
        LogTarget(frame, "read-fbo", static_cast<unsigned>(state.read_fb), read_fbo_stats);
    }
    LogTarget(frame, "window", 0, window_stats);
    ARMBAT_LOG_INFO(
        "Armbat",
        "glframe #%llu errors: egl=[%s] gl=[%s] alerts=[%s]",
        frame, egl_errors.empty() ? "none" : egl_errors.c_str(),
        gl_errors.empty() ? "none" : gl_errors.c_str(), alert_text.c_str());
}

}  // namespace frame
}  // namespace armbat
