// Checks that the GLES handlers take a draw's buffers and arrays from the
// driver, against the device's own one in pbuffer contexts. Each case is one a
// record of the guest's own calls gets wrong: the arrays and the element buffer
// belong to the bound vertex array object, the other bindings to the current
// context, a GLES 1.x context has no pixel buffers, and an enabled array the
// draw does not read is no reason to refuse it. The OES blend calls are here for
// the same two kinds of context: the driver has them under another name in each.
//
// A case that fails can end the process: the driver then reads an array past its
// mapping.
#include <EGL/egl.h>
#include <GLES3/gl31.h>
// After gl31.h, for GL_TEXTURE_BUFFER_EXT.
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <string.h>

#include <array>
#include <initializer_list>
#include <string>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/hle.h"

namespace {

constexpr std::uint32_t kReturnTrap = 0x00001000;
constexpr std::uint32_t kStack = 0x00100000;
constexpr std::uint32_t kStackSize = 0x00010000;
constexpr std::uint32_t kData = 0x00200000;
constexpr std::uint32_t kDataSize = 0x00010000;
constexpr std::uint32_t kStubBase = 0x00e00000;
constexpr std::uint32_t kUnmapped = 0x30000000;
// GLES 1.x names, which the GLES 3 header does not have.
constexpr GLenum kVertexArray = 0x8074;
constexpr GLenum kTexCoordArray = 0x8078;
constexpr GLenum kClientActiveTexture = 0x84e1;
constexpr GLenum kReadOnlyOes = 0x88b8;   // GL_READ_ONLY_OES
constexpr GLenum kWriteOnlyOes = 0x88b9;  // GL_WRITE_ONLY_OES
constexpr std::uint32_t kOne = 0x3f800000;  // 1.0f

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

// A guest that calls the GL imports the way a library does.
class Guest {
public:
    bool Start() {
        if (!arena_.Ok() || !arena_.Map(kReturnTrap, 0x1000) ||
            !arena_.Map(kStack, kStackSize) || !arena_.Map(kData, kDataSize)) {
            return false;
        }
        const std::uint32_t halt = 0xEF000000u;  // svc #0
        memcpy(arena_.Ptr(kReturnTrap), &halt, sizeof(halt));
        machine_.SetReturnTrap(kReturnTrap);
        machine_.SetSp(kStack + kStackSize - 64);
        armbat::RegisterGlesFunctions(registry_);
        std::string error;
        return registry_.Prepare(&error);
    }

    std::uint32_t Call(const char* name, std::initializer_list<std::uint32_t> arguments) {
        return machine_.CallFunction(registry_.Resolve(name), arguments);
    }

    // Copies `value` into guest memory at `offset` and returns its address.
    template <typename T>
    std::uint32_t Put(std::uint32_t offset, const T& value) {
        memcpy(arena_.Ptr(kData + offset), &value, sizeof(value));
        return kData + offset;
    }

    void* Host(std::uint32_t address) { return arena_.Ptr(address); }

    std::uint32_t Name(const char* generator) {
        Call(generator, {1, kData});
        std::uint32_t name = 0;
        memcpy(&name, arena_.Ptr(kData), sizeof(name));
        return name;
    }

private:
    armbat::GuestArena arena_;
    armbat::A32Machine machine_{arena_};
    armbat::HleRegistry registry_{machine_, arena_, kStubBase};
};

// `name` is the attribute at location 0.
GLuint Program(const std::string& name = "position") {
    const std::string source =
        "attribute vec4 " + name + ";\nvoid main() { gl_Position = " + name + "; }\n";
    const char* const vertex = source.c_str();
    const char* const fragment = "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
    const GLuint program = glCreateProgram();
    for (const auto& [type, text] : {std::pair{GL_VERTEX_SHADER, vertex},
                                     std::pair{GL_FRAGMENT_SHADER, fragment}}) {
        const GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &text, nullptr);
        glCompileShader(shader);
        glAttachShader(program, shader);
    }
    glBindAttribLocation(program, 0, name.c_str());
    glLinkProgram(program);
    return program;
}

void Clear() {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

bool Drawn() {
    unsigned char pixel[4] = {};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    return pixel[0] == 255;
}

// Sets the blend state through the OES names and reads it back from the driver.
bool BlendsThroughOesNames(Guest& guest) {
    guest.Call("glBlendFuncSeparateOES",
               {GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA});
    guest.Call("glBlendEquationOES", {GL_FUNC_SUBTRACT});
    int alpha_equation = 0;
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &alpha_equation);
    guest.Call("glBlendEquationSeparateOES", {GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD});
    int state[4] = {};
    glGetIntegerv(GL_BLEND_SRC_RGB, &state[0]);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &state[1]);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &state[2]);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &state[3]);
    return alpha_equation == GL_FUNC_SUBTRACT && state[0] == GL_SRC_ALPHA && state[1] == GL_ONE &&
           state[2] == GL_FUNC_REVERSE_SUBTRACT && state[3] == GL_FUNC_ADD &&
           glGetError() == GL_NO_ERROR;
}

struct Triangle {
    float corners[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
};
// Three indices the draw must not use, then the triangle's.
struct Indices {
    std::uint16_t values[6] = {0, 0, 0, 0, 1, 2};
};

}  // namespace

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);  // a case that crashes still names itself
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                        EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    const EGLint surface_attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglInitialize(display, nullptr, nullptr) ||
        !eglChooseConfig(display, config_attributes, &config, 1, &configs) || configs == 0) {
        printf("no EGL config for a pbuffer\n");
        return 2;
    }
    const EGLSurface surface = eglCreatePbufferSurface(display, config, surface_attributes);
    const EGLContext first = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    const EGLContext second = eglCreateContext(display, config, first, context_attributes);
    const EGLContext stranger =
        eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    const EGLint fixed_config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                                              EGL_RENDERABLE_TYPE, EGL_OPENGL_ES_BIT, EGL_RED_SIZE,
                                              8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE,
                                              8, EGL_NONE};
    const EGLint fixed_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 1, EGL_NONE};
    EGLConfig fixed_config = nullptr;
    eglChooseConfig(display, fixed_config_attributes, &fixed_config, 1, &configs);
    const EGLSurface fixed_surface =
        eglCreatePbufferSurface(display, fixed_config, surface_attributes);
    const EGLContext fixed =
        eglCreateContext(display, fixed_config, EGL_NO_CONTEXT, fixed_attributes);
    if (surface == EGL_NO_SURFACE || first == EGL_NO_CONTEXT || second == EGL_NO_CONTEXT ||
        stranger == EGL_NO_CONTEXT ||
        fixed_surface == EGL_NO_SURFACE || fixed == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, first)) {
        printf("no GLES 3 and GLES 1 contexts\n");
        return 2;
    }
    printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    Guest guest;
    if (!guest.Start()) {
        printf("the guest does not start\n");
        return 2;
    }
    const GLuint program = Program();
    glUseProgram(program);
    const std::uint32_t triangle = guest.Put(0x100, Triangle{});
    const std::uint32_t indices = guest.Put(0x200, Indices{});

    printf("the OES blend calls\n");
    Check(BlendsThroughOesNames(guest), "set the state of a GLES 3 context");
    eglMakeCurrent(display, fixed_surface, fixed_surface, fixed);
    Check(BlendsThroughOesNames(guest), "set the state of a GLES 1.x context");
    eglMakeCurrent(display, surface, surface, first);

    printf("a vertex array object brings its own element buffer\n");
    const std::uint32_t object = guest.Name("glGenVertexArrays");
    const std::uint32_t vertices = guest.Name("glGenBuffers");
    const std::uint32_t elements = guest.Name("glGenBuffers");
    guest.Call("glBindVertexArray", {object});
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, vertices});
    guest.Call("glBufferData", {GL_ARRAY_BUFFER, sizeof(Triangle), triangle, GL_STATIC_DRAW});
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, 0});
    guest.Call("glEnableVertexAttribArray", {0});
    guest.Call("glBindBuffer", {GL_ELEMENT_ARRAY_BUFFER, elements});
    guest.Call("glBufferData",
               {GL_ELEMENT_ARRAY_BUFFER, sizeof(Indices), indices, GL_STATIC_DRAW});
    guest.Call("glBindVertexArray", {0});
    guest.Call("glBindBuffer", {GL_ELEMENT_ARRAY_BUFFER, 0});
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
    Clear();
    guest.Call("glBindVertexArray", {object});
    guest.Call("glDrawElements", {GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 6});
    Check(Drawn(), "a draw at an offset into it reaches the driver");
    guest.Call("glBindVertexArray", {0});

    printf("a second context has bindings of its own\n");
    eglMakeCurrent(display, surface, surface, second);
    glUseProgram(program);
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, vertices});
    eglMakeCurrent(display, surface, surface, first);
    Clear();
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, triangle});
    guest.Call("glEnableVertexAttribArray", {0});
    void* pointer = nullptr;  // as the driver has it
    glGetVertexAttribPointerv(0, GL_VERTEX_ATTRIB_ARRAY_POINTER, &pointer);
    Check(pointer == guest.Host(triangle),
          "a client array stays a pointer while the other one has a buffer bound");
    // Again without the other binding in between: a wrong pointer would end the
    // cases below inside the driver.
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, triangle});
    guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
    Check(Drawn(), "a client array is drawn");

    printf("an enabled array the program does not read\n");
    Clear();
    guest.Call("glEnableVertexAttribArray", {5});
    guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
    Check(Drawn(), "does not stop the draw");
    guest.Call("glDisableVertexAttribArray", {5});

    const auto drawn = [&] {
        Clear();
        guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
        return Drawn();
    };
    const auto refused = [&] {
        const std::uint64_t before = armbat::GraphicsRejectedBuffers();
        return !drawn() && armbat::GraphicsRejectedBuffers() == before + 1;
    };
    // The first corner is mapped, the other two are not.
    const std::uint32_t cut_off = kData + kDataSize - 12;

    printf("a client array the draw reads past its mapping\n");
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, cut_off});
    Check(refused(), "is still refused");
    const std::uint64_t rejected = armbat::GraphicsRejectedBuffers();
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, kUnmapped});
    Check(armbat::GraphicsRejectedBuffers() == rejected + 1, "and so is an unmapped pointer");

    printf("two vertex array objects, one with a client array and one with a buffer\n");
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, triangle});
    for (int i = 0; i < 2; ++i) {
        guest.Call("glBindVertexArray", {object});
        Check(drawn(), "the buffer is drawn");
        guest.Call("glBindVertexArray", {0});
        Check(drawn(), "the client array is drawn");
    }
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, cut_off});
    guest.Call("glBindVertexArray", {object});
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, vertices});
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, 0});
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
    Check(drawn(), "a client array past its mapping does not stop the one with the buffer");
    guest.Call("glBindVertexArray", {0});
    Check(refused(), "and is refused once its own is bound again");

    printf("two contexts, one with a client array and one with a buffer\n");
    eglMakeCurrent(display, surface, surface, second);
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, vertices});
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, 0});
    guest.Call("glEnableVertexAttribArray", {0});
    Check(drawn(), "the buffer is drawn");
    eglMakeCurrent(display, surface, surface, first);
    Check(refused(), "the client array past its mapping is refused");

    printf("an attribute with a name of 200 letters\n");
    glUseProgram(Program(std::string(200, 'p')));
    Check(refused(), "has its client array refused");
    glUseProgram(Program(std::string(256, 'p')));
    Check(refused(), "and with 256, the most GLSL ES 1.00 allows");
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, triangle});
    Check(drawn(), "and a mapped one drawn");
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");

    printf("a context with pixel buffers and one without\n");
    struct Pixel {
        unsigned char value[4];
    };
    const std::uint32_t red = guest.Put(0x300, Pixel{{255, 0, 0, 255}});
    const std::uint32_t green = guest.Put(0x304, Pixel{{0, 255, 0, 255}});
    const std::uint32_t pixels = guest.Name("glGenBuffers");
    const std::uint32_t texture = guest.Name("glGenTextures");
    guest.Call("glBindBuffer", {GL_PIXEL_UNPACK_BUFFER, pixels});
    guest.Call("glBufferData", {GL_PIXEL_UNPACK_BUFFER, 4, red, GL_STATIC_DRAW});
    const auto upload = [&](std::uint32_t source) {
        guest.Call("glTexImage2D", {GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                                    source});
    };
    eglMakeCurrent(display, fixed_surface, fixed_surface, fixed);
    printf("%s\n", glGetString(GL_VERSION));
    const std::uint32_t fixed_texture = guest.Name("glGenTextures");
    guest.Call("glBindTexture", {GL_TEXTURE_2D, fixed_texture});
    const std::uint64_t uploads = armbat::GraphicsRejectedBuffers();
    upload(green);
    Check(armbat::GraphicsRejectedBuffers() == uploads && glGetError() == GL_NO_ERROR,
          "an upload without them leaves no GL error");
    eglMakeCurrent(display, surface, surface, first);
    guest.Call("glBindTexture", {GL_TEXTURE_2D, texture});
    upload(0);
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    Pixel read{};
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, read.value);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    Check(read.value[0] == 255 && read.value[1] == 0 && glGetError() == GL_NO_ERROR,
          "with them bound again the upload comes from the buffer");

    printf("an element buffer of the same name in a context that shares nothing\n");
    // Its last corner is far past the mapping of the client array.
    const Indices far{{0, 0, 0, 0, 1, 60000}};
    const std::uint32_t far_indices = guest.Put(0x400, far);
    const std::uint32_t shared = guest.Name("glGenBuffers");
    const auto enter = [&](EGLContext context) {
        eglMakeCurrent(display, surface, surface, context);
        guest.Call("glBindBuffer", {GL_ELEMENT_ARRAY_BUFFER, shared});
    };
    const auto fill = [&](std::uint32_t source) {
        guest.Call("glBufferData",
                   {GL_ELEMENT_ARRAY_BUFFER, sizeof(Indices), source, GL_STATIC_DRAW});
    };
    const auto drawn_by_index = [&] {
        Clear();
        guest.Call("glDrawElements", {GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, 6});
        return Drawn();
    };
    const auto refused_by_index = [&] {
        const std::uint64_t before = armbat::GraphicsRejectedBuffers();
        return !drawn_by_index() && armbat::GraphicsRejectedBuffers() == before + 1;
    };
    eglMakeCurrent(display, surface, surface, stranger);
    glUseProgram(Program());
    for (const EGLContext context : {stranger, first}) {
        enter(context);
        guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
        guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, triangle});
        guest.Call("glEnableVertexAttribArray", {0});
    }
    fill(far_indices);
    enter(stranger);
    fill(indices);
    Check(drawn_by_index(), "the draw goes by its own indices");
    enter(first);
    Check(refused_by_index(), "and so does the other context's, which is refused");
    enter(second);
    fill(indices);
    enter(first);
    Check(drawn_by_index(), "new indices from a context that shares it count");
    enter(second);
    fill(far_indices);
    enter(stranger);
    guest.Put(0, shared);
    guest.Call("glDeleteBuffers", {1, kData});
    enter(first);
    Check(refused_by_index(), "deleting the other one's buffer changes nothing");

    enter(stranger);
    fill(indices);
    const auto map = [&] {
        return guest.Call("glMapBufferRange",
                          {GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(Indices), GL_MAP_WRITE_BIT});
    };
    enter(first);
    const std::uint32_t own = map();
    enter(stranger);
    const std::uint32_t other = map();
    Check(own != 0 && other != 0 && own != other, "both are mapped at once");
    if (own != 0 && other != 0) {
        memcpy(guest.Host(other), &far, sizeof(far));
        memcpy(guest.Host(own), guest.Host(indices), sizeof(Indices));
    }
    enter(first);
    guest.Call("glUnmapBuffer", {GL_ELEMENT_ARRAY_BUFFER});
    Indices written;
    if (const void* const bytes = glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(Indices),
                                                   GL_MAP_READ_BIT)) {
        memcpy(&written, bytes, sizeof(written));
        glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
    }
    Check(memcmp(&written, guest.Host(indices), sizeof(written)) == 0,
          "and each takes what was written to its own range");
    Check(drawn_by_index(), "a draw goes by the indices written there");
    enter(stranger);
    Check(guest.Call("glUnmapBuffer", {GL_ELEMENT_ARRAY_BUFFER}) == 1, "the other stays mapped");
    Check(refused_by_index(), "and is refused by those written to the other");
    enter(first);
    const std::uint32_t corners = guest.Call(
        "glMapBufferRange", {GL_ELEMENT_ARRAY_BUFFER, 6, 6,
                             GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT});
    Check(corners != 0, "a part of it is mapped");
    if (corners != 0) {
        memcpy(guest.Host(corners), &far.values[3], 6);
    }
    guest.Call("glFlushMappedBufferRange", {GL_ELEMENT_ARRAY_BUFFER, 0, 6});
    Check(refused_by_index(), "and what is flushed there counts before the unmap");
    guest.Call("glUnmapBuffer", {GL_ELEMENT_ARRAY_BUFFER});

    // A mapping that only writes keeps what the guest leaves alone.
    fill(far_indices);
    const auto holds = [](const Indices& expected) {
        Indices now{};
        if (const void* const bytes = glMapBufferRange(
                GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(Indices), GL_MAP_READ_BIT)) {
            memcpy(&now, bytes, sizeof(now));
            glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
        }
        return memcmp(&now, &expected, sizeof(now)) == 0;
    };
    const auto write_corners = [&](std::uint32_t address) {
        if (address != 0) {
            memcpy(guest.Host(address), &far.values[1], 2 * sizeof(far.values[0]));
        }
        guest.Call("glUnmapBuffer", {GL_ELEMENT_ARRAY_BUFFER});
        return address != 0 && holds(far);
    };
    Check(write_corners(map()), "a write to a part of a mapping leaves the rest");
    Check(write_corners(guest.Call("glMapBufferOES", {GL_ELEMENT_ARRAY_BUFFER, kWriteOnlyOes})),
          "also through the OES name");
    fill(far_indices);
    const std::uint32_t flushed = guest.Call(
        "glMapBufferRange", {GL_ELEMENT_ARRAY_BUFFER, 0, sizeof(Indices),
                             GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT});
    if (flushed != 0) {
        const Indices sevens{{7, 7, 7, 7, 7, 7}};
        memcpy(guest.Host(flushed), &sevens, sizeof(sevens));
    }
    guest.Call("glFlushMappedBufferRange",
               {GL_ELEMENT_ARRAY_BUFFER, 2, 2 * sizeof(far.values[0])});
    guest.Call("glUnmapBuffer", {GL_ELEMENT_ARRAY_BUFFER});
    Check(holds({{0, 7, 7, 0, 1, 60000}}), "of an explicit mapping only what is flushed counts");

    printf("a buffer the GPU wrote\n");
    const GLuint own_program = Program();
    // The guest writes the first word of four, the other three are the GPU's.
    const auto keeps = [&](GLenum target, std::uint32_t expected) {
        const std::uint32_t words =
            guest.Call("glMapBufferRange", {target, 0, 16, GL_MAP_WRITE_BIT});
        if (words == 0) {
            return false;
        }
        const std::uint32_t mine = 0x12345678;
        memcpy(guest.Host(words), &mine, sizeof(mine));
        guest.Call("glUnmapBuffer", {target});
        std::uint32_t now[4] = {};
        if (const void* const bytes = glMapBufferRange(target, 0, 16, GL_MAP_READ_BIT)) {
            memcpy(now, bytes, sizeof(now));
            glUnmapBuffer(target);
        }
        return now[0] == mine && now[1] == expected && now[2] == expected && now[3] == expected;
    };
    const auto zeroed = [&](GLenum target) {
        const std::uint32_t name = guest.Name("glGenBuffers");
        guest.Call("glBindBuffer", {target, name});
        guest.Call("glBufferData",
                   {target, 16, guest.Put(0x700, std::array<std::uint32_t, 4>{}), GL_STREAM_READ});
        return name;
    };
    zeroed(GL_PIXEL_PACK_BUFFER);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    guest.Call("glReadPixels", {0, 0, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, 0});
    Check(keeps(GL_PIXEL_PACK_BUFFER, 0xffffffff), "by glReadPixels keeps what it wrote");
    // The driver refuses to read back a buffer that is mapped already.
    const auto refused_while_mapped = [&](GLbitfield access) {
        const void* const busy = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, 16, GL_MAP_READ_BIT);
        const std::uint32_t mapped =
            guest.Call("glMapBufferRange", {GL_PIXEL_PACK_BUFFER, 0, 16, access});
        glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        while (glGetError() != GL_NO_ERROR) {
        }
        return busy != nullptr && mapped == 0;
    };
    Check(refused_while_mapped(GL_MAP_WRITE_BIT),
          "and is not mapped when that cannot be read back");
    const auto replace = [&](GLenum target) {
        guest.Call("glBufferData",
                   {target, 16, guest.Put(0x700, std::array<std::uint32_t, 4>{}), GL_STREAM_READ});
    };
    replace(GL_PIXEL_PACK_BUFFER);
    // Written past the container, so only a read back would find it.
    glBufferSubData(GL_PIXEL_PACK_BUFFER, 0, 16, std::array{1u, 1u, 1u, 1u}.data());
    Check(keeps(GL_PIXEL_PACK_BUFFER, 0), "and is not read back once glBufferData replaced it");
    Check(refused_while_mapped(GL_MAP_READ_BIT), "but a mapping that reads needs the read back");
    guest.Call("glBindBuffer", {GL_PIXEL_PACK_BUFFER, 0});

    const char* const captured[] = {"gl_Position"};
    const GLuint capture = Program();
    glTransformFeedbackVaryings(capture, 1, captured, GL_INTERLEAVED_ATTRIBS);
    glLinkProgram(capture);
    glUseProgram(capture);
    glDisableVertexAttribArray(0);
    glVertexAttrib4f(0, 1, 1, 1, 1);
    const std::uint32_t feedback = zeroed(GL_TRANSFORM_FEEDBACK_BUFFER);
    guest.Call("glBindBufferBase", {GL_TRANSFORM_FEEDBACK_BUFFER, 0, feedback});
    const auto run_capture = [&] {
        guest.Call("glBeginTransformFeedback", {GL_POINTS});
        guest.Call("glDrawArrays", {GL_POINTS, 0, 1});
        guest.Call("glEndTransformFeedback", {});
    };
    run_capture();
    Check(keeps(GL_TRANSFORM_FEEDBACK_BUFFER, kOne), "by transform feedback too");
    replace(GL_TRANSFORM_FEEDBACK_BUFFER);
    run_capture();
    Check(keeps(GL_TRANSFORM_FEEDBACK_BUFFER, kOne), "also into new storage while it is bound");
    guest.Call("glBindBufferBase", {GL_TRANSFORM_FEEDBACK_BUFFER, 0, 0});

    const char* const fill_with_ones =
        "#version 310 es\n"
        "layout(local_size_x = 1) in;\n"
        "layout(std430, binding = 0) buffer Words { uint words[4]; };\n"
        "void main() { for (int i = 0; i < 4; ++i) words[i] = 1u; }\n";
    int minor = 0;
    glGetIntegerv(GL_MINOR_VERSION, &minor);
    if (minor >= 1) {
        const GLuint compute = glCreateShaderProgramv(GL_COMPUTE_SHADER, 1, &fill_with_ones);
        glUseProgram(compute);
        const std::uint32_t storage = zeroed(GL_SHADER_STORAGE_BUFFER);
        guest.Call("glBindBufferRange", {GL_SHADER_STORAGE_BUFFER, 0, storage, 0, 16});
        guest.Call("glDispatchCompute", {1, 1, 1});
        guest.Call("glMemoryBarrier", {GL_BUFFER_UPDATE_BARRIER_BIT});
        Check(keeps(GL_SHADER_STORAGE_BUFFER, 1), "and by a compute shader");
        guest.Call("glBindBufferBase", {GL_SHADER_STORAGE_BUFFER, 0, 0});
    }
    glUseProgram(own_program);
    glEnableVertexAttribArray(0);

    printf("a buffer the container does not know\n");
    constexpr GLenum kTarget = GL_COPY_WRITE_BUFFER;
    using Words = std::array<std::uint32_t, 4>;
    constexpr Words kOnes = {1, 1, 1, 1};
    const std::uint32_t ones = guest.Put(0x740, kOnes);
    // The guest's oldest error, with the ones after it dropped.
    const auto error = [&] {
        const std::uint32_t oldest = guest.Call("glGetError", {});
        while (guest.Call("glGetError", {}) != GL_NO_ERROR) {
        }
        return oldest;
    };
    const auto map_words = [&](std::uint32_t offset, GLbitfield access) {
        return guest.Call("glMapBufferRange", {kTarget, offset, 16, access});
    };
    const auto upload_words = [&](std::uint32_t source, GLenum usage) {
        guest.Call("glBufferData", {kTarget, 16, source, usage});
    };
    error();
    zeroed(kTarget);
    // The guest's Java half calls the driver itself.
    glBufferData(kTarget, 32, nullptr, GL_STATIC_DRAW);
    glBufferSubData(kTarget, 0, 16, kOnes.data());
    Check(keeps(kTarget, 1), "that Java filled keeps its contents");
    guest.Call("glBindBuffer", {kTarget, guest.Name("glGenBuffers")});
    glBufferData(kTarget, 16, kOnes.data(), GL_STATIC_DRAW);
    guest.Call("glBufferSubData", {kTarget, 12, 4, ones});
    Check(keeps(kTarget, 1), "also after an upload to a part of it");

    guest.Call("glBufferData", {kTarget, 40u << 20, 0, GL_STATIC_DRAW});
    glBufferSubData(kTarget, 0, 16, kOnes.data());
    Check(keeps(kTarget, 1), "one too large for a copy");
    // Written past the container again, so only a read back finds it.
    const std::uint32_t counters = zeroed(kTarget);
    guest.Call("glBindBufferBase", {GL_ATOMIC_COUNTER_BUFFER, 0, counters});
    guest.Call("glBindBufferBase", {GL_ATOMIC_COUNTER_BUFFER, 0, 0});
    glBufferSubData(kTarget, 0, 16, kOnes.data());
    Check(keeps(kTarget, 1), "one that had atomic counters");
    guest.Call("glTexBufferEXT", {GL_TEXTURE_BUFFER_EXT, GL_RGBA8, zeroed(kTarget)});
    glBufferSubData(kTarget, 0, 16, kOnes.data());
    Check(keeps(kTarget, 1), "one behind a buffer texture");
    error();

    const std::uint32_t gone = zeroed(GL_ARRAY_BUFFER);
    eglMakeCurrent(display, surface, surface, second);
    guest.Call("glDeleteBuffers", {1, guest.Put(0, gone)});
    eglMakeCurrent(display, surface, surface, first);
    zeroed(kTarget);
    int still_bound = 0;
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &still_bound);
    Check(still_bound == static_cast<int>(gone) && glIsBuffer(gone) == GL_FALSE,
          "one another context deleted is not made again");
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});

    const std::uint32_t kept = guest.Name("glGenVertexArrays");
    const std::uint32_t orphan = guest.Name("glGenBuffers");
    guest.Call("glBindVertexArray", {kept});
    guest.Call("glBindBuffer", {GL_ELEMENT_ARRAY_BUFFER, orphan});
    guest.Call("glBufferData", {GL_ELEMENT_ARRAY_BUFFER, 16, ones, GL_STATIC_DRAW});
    guest.Call("glBindVertexArray", {0});
    guest.Call("glDeleteBuffers", {1, guest.Put(0, orphan)});
    guest.Call("glBindVertexArray", {kept});
    Check(keeps(GL_ELEMENT_ARRAY_BUFFER, 1), "one deleted while a vertex array object has it too");
    guest.Call("glBindVertexArray", {0});

    printf("calls the driver refuses\n");
    zeroed(kTarget);
    guest.Call("glBufferSubData", {kTarget, 8, 16, ones});
    Check(error() == GL_INVALID_VALUE && keeps(kTarget, 0), "an upload past the end changes nothing");
    Check(map_words(8, GL_MAP_WRITE_BIT) == 0 && error() == GL_INVALID_VALUE,
          "a mapping past the end fails");
    Check(map_words(0, 0) == 0 && error() == GL_INVALID_OPERATION &&
              map_words(0, GL_MAP_READ_BIT | GL_MAP_INVALIDATE_RANGE_BIT) == 0 &&
              error() == GL_INVALID_OPERATION &&
              map_words(0, GL_MAP_READ_BIT | GL_MAP_FLUSH_EXPLICIT_BIT) == 0 &&
              error() == GL_INVALID_OPERATION,
          "and so do flags that do not go together");
    Check(map_words(0, GL_MAP_WRITE_BIT | 0x0100) == 0 && error() == GL_INVALID_VALUE,
          "and flags that do not exist");
    Check(guest.Call("glMapBufferRange", {GL_TEXTURE_2D, 0, 16, GL_MAP_WRITE_BIT}) == 0 &&
              error() == GL_INVALID_ENUM,
          "and a target that is none");
    const std::uint32_t listed = guest.Call("glGetString", {GL_EXTENSIONS});
    Check(listed != 0 && strstr(static_cast<const char*>(guest.Host(listed)),
                                "GL_EXT_buffer_storage") == nullptr,
          "persistent mappings are not offered");
    guest.Call("glBindBuffer", {GL_PIXEL_PACK_BUFFER, zeroed(kTarget)});
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    guest.Call("glReadPixels", {0, 0, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, 0});
    guest.Call("glBindBuffer", {GL_PIXEL_PACK_BUFFER, 0});
    upload_words(ones, 0);
    Check(error() == GL_INVALID_ENUM && keeps(kTarget, 0xffffffff),
          "glBufferData with a wrong usage leaves what the GPU wrote");

    printf("a buffer that is mapped\n");
    upload_words(ones, GL_STATIC_DRAW);
    const std::uint32_t held = map_words(0, GL_MAP_WRITE_BIT);
    Check(held != 0 && map_words(0, GL_MAP_WRITE_BIT) == 0 && error() == GL_INVALID_OPERATION,
          "is not mapped again");
    upload_words(guest.Put(0x700, Words{}), GL_STATIC_DRAW);
    Check(guest.Call("glUnmapBuffer", {kTarget}) == 0 && keeps(kTarget, 0),
          "is unmapped by glBufferData, which wins");
    const std::uint32_t one = zeroed(kTarget);
    map_words(0, GL_MAP_WRITE_BIT);
    const std::uint32_t two = zeroed(kTarget);
    map_words(0, GL_MAP_WRITE_BIT);
    zeroed(kTarget);
    Check(guest.Call("glUnmapBuffer", {kTarget}) == 0, "is not guessed when there are two");
    guest.Call("glBindBuffer", {kTarget, one});
    upload_words(ones, GL_STATIC_DRAW);
    zeroed(kTarget);
    Check(guest.Call("glUnmapBuffer", {kTarget}) == 1, "but found when the other has new storage");
    guest.Call("glBindBuffer", {kTarget, two});
    Check(map_words(0, GL_MAP_WRITE_BIT) != 0 && guest.Call("glUnmapBuffer", {kTarget}) == 1,
          "and can be mapped again then");
    guest.Call("glEnable", {GL_TEXTURE_2D_ARRAY});
    const std::uint32_t mapped = map_words(0, GL_MAP_READ_BIT);
    guest.Call("glUnmapBuffer", {kTarget});
    Check(mapped != 0 && error() == GL_INVALID_ENUM, "leaves the guest's own GL error alone");
    guest.Call("glBindBuffer", {kTarget, 0});

    enter(stranger);
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");
    enter(first);
    Check(glGetError() == GL_NO_ERROR, "in neither context");

    printf("a GLES 1 mapping that only writes\n");
    eglMakeCurrent(display, fixed_surface, fixed_surface, fixed);
    const char* const extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    const bool readable = strstr(extensions, "GL_EXT_map_buffer_range") != nullptr;
    printf("  (the driver can %sread a buffer back here)\n", readable ? "" : "not ");
    const auto map_fixed = [&](GLenum access) {
        return guest.Call("glMapBufferOES", {GL_ARRAY_BUFFER, access});
    };
    // The guest writes the first word, the others are one.
    const auto keeps_fixed = [&] {
        const std::uint32_t words = map_fixed(kWriteOnlyOes);
        if (words == 0) {
            return false;
        }
        const std::uint32_t mine = 0x12345678;
        memcpy(guest.Host(words), &mine, sizeof(mine));
        guest.Call("glUnmapBufferOES", {GL_ARRAY_BUFFER});
        const std::uint32_t now = map_fixed(kReadOnlyOes);
        const Words expected = {mine, 1, 1, 1};
        const bool same = now != 0 && memcmp(guest.Host(now), &expected, sizeof(expected)) == 0;
        guest.Call("glUnmapBufferOES", {GL_ARRAY_BUFFER});
        return same || (now == 0 && !readable);
    };
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, guest.Name("glGenBuffers")});
    guest.Call("glBufferData", {GL_ARRAY_BUFFER, 16, ones, GL_STATIC_DRAW});
    Check(keeps_fixed(), "keeps what the guest leaves alone");
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, guest.Name("glGenBuffers")});
    glBufferData(GL_ARRAY_BUFFER, 16, kOnes.data(), GL_STATIC_DRAW);
    Check(readable ? keeps_fixed() : map_fixed(kWriteOnlyOes) == 0,
          readable ? "also in a buffer Java filled" : "and fails when it cannot be read back");
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
    error();

    printf("a GLES 1 draw with two texture units\n");
    guest.Call("glEnableClientState", {kVertexArray});
    guest.Call("glVertexPointer", {3, GL_FLOAT, 0, triangle});
    guest.Call("glColor4f", {kOne, 0, 0, kOne});
    Check(drawn(), "a client array is drawn");
    guest.Call("glClientActiveTexture", {GL_TEXTURE0});
    guest.Call("glEnableClientState", {kTexCoordArray});
    guest.Call("glTexCoordPointer", {3, GL_FLOAT, 0, cut_off});
    guest.Call("glClientActiveTexture", {GL_TEXTURE1});
    guest.Call("glEnableClientState", {kTexCoordArray});
    guest.Call("glTexCoordPointer", {3, GL_FLOAT, 0, triangle});
    Check(drawn(), "coordinates past their mapping do not matter without a texture");
    guest.Call("glEnable", {GL_TEXTURE_2D});
    Check(refused(), "and are refused with one, though the other unit's are fine");
    int unit = 0;
    glGetIntegerv(kClientActiveTexture, &unit);
    Check(unit == GL_TEXTURE1 && glGetError() == GL_NO_ERROR,
          "the unit stays selected and no GL error is left");

    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglTerminate(display);
    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
