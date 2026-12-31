// Checks that the GLES handlers take a draw's buffers and arrays from the
// driver, against the device's own one in pbuffer contexts. Each case is one a
// record of the guest's own calls gets wrong: the arrays and the element buffer
// belong to the bound vertex array object, the other bindings to the current
// context, a GLES 1.x context has no pixel buffers, and an enabled array the
// draw does not read is no reason to refuse it. The OES calls for blending, vertex
// array objects and program binaries are here because the kind of context decides
// which name works, the OES one or the core one.
//
// A case that fails can end the process: the driver then reads an array past its
// mapping.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <string.h>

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

// Creates, attaches and queries a framebuffer object through either the OES
// names or the core names.
bool FramebufferThroughNames(Guest& guest, bool oes) {
    const auto pick = [oes](const char* base) {
        return oes ? std::string(base) + "OES" : std::string(base);
    };
    const auto gen_framebuffers = pick("glGenFramebuffers");
    const auto delete_framebuffers = pick("glDeleteFramebuffers");
    const auto bind_framebuffer = pick("glBindFramebuffer");
    const auto check_framebuffer = pick("glCheckFramebufferStatus");
    const auto is_framebuffer = pick("glIsFramebuffer");
    const auto framebuffer_renderbuffer = pick("glFramebufferRenderbuffer");
    const auto gen_renderbuffers = pick("glGenRenderbuffers");
    const auto delete_renderbuffers = pick("glDeleteRenderbuffers");
    const auto bind_renderbuffer = pick("glBindRenderbuffer");
    const auto is_renderbuffer = pick("glIsRenderbuffer");
    const auto renderbuffer_storage = pick("glRenderbufferStorage");
    const auto get_attachment = pick("glGetFramebufferAttachmentParameteriv");
    const auto get_renderbuffer = pick("glGetRenderbufferParameteriv");

    guest.Call(gen_framebuffers.c_str(), {1, kData});
    std::uint32_t framebuffer = 0;
    memcpy(&framebuffer, guest.Host(kData), sizeof(framebuffer));
    guest.Call(gen_renderbuffers.c_str(), {1, kData});
    std::uint32_t renderbuffer = 0;
    memcpy(&renderbuffer, guest.Host(kData), sizeof(renderbuffer));
    guest.Call(bind_renderbuffer.c_str(), {GL_RENDERBUFFER, renderbuffer});
    guest.Call(renderbuffer_storage.c_str(), {GL_RENDERBUFFER, GL_RGBA4, 4, 4});
    guest.Call(bind_framebuffer.c_str(), {GL_FRAMEBUFFER, framebuffer});
    guest.Call(framebuffer_renderbuffer.c_str(),
               {GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, renderbuffer});
    const bool complete =
        guest.Call(check_framebuffer.c_str(), {GL_FRAMEBUFFER}) == GL_FRAMEBUFFER_COMPLETE;
    const bool is_fb = guest.Call(is_framebuffer.c_str(), {framebuffer}) == GL_TRUE;
    const bool is_rb = guest.Call(is_renderbuffer.c_str(), {renderbuffer}) == GL_TRUE;
    guest.Call(get_renderbuffer.c_str(), {GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, kData});
    int width = 0;
    memcpy(&width, guest.Host(kData), sizeof(width));
    guest.Call(get_attachment.c_str(),
               {GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                kData + 8});
    int attached = 0;
    memcpy(&attached, guest.Host(kData + 8), sizeof(attached));
    guest.Call(bind_framebuffer.c_str(), {GL_FRAMEBUFFER, 0});
    guest.Put(0, framebuffer);
    guest.Call(delete_framebuffers.c_str(), {1, kData});
    guest.Put(0, renderbuffer);
    guest.Call(delete_renderbuffers.c_str(), {1, kData});
    const bool no_error = guest.Call("glGetError", {}) == GL_NO_ERROR;
    return framebuffer != 0 && renderbuffer != 0 && complete && is_fb && is_rb &&
           width == 4 && static_cast<std::uint32_t>(attached) == renderbuffer && no_error;
}

struct Triangle {
    float corners[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
};
// A triangle without an area, which draws nothing.
struct Point {
    float corners[9] = {};
};
// Three indices the draw must not use, then the triangle's.
struct Indices {
    std::uint16_t values[6] = {0, 0, 0, 0, 1, 2};
};

// Names, binds and deletes vertex array objects through the OES names. False if the
// driver does not have them.
bool CheckOesVertexArrays(Guest& guest, const char* context) {
    printf("the OES vertex array calls in a %s context\n", context);
    const auto* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
    if (extensions == nullptr || strstr(extensions, "GL_OES_vertex_array_object") == nullptr) {
        printf("  skipped: the driver does not have them\n");
        return false;
    }
    const std::uint32_t one = guest.Name("glGenVertexArraysOES");
    const std::uint32_t two = guest.Name("glGenVertexArraysOES");
    Check(one != 0 && two != 0 && one != two, "name a new object each time");
    const auto binds = [&](std::uint32_t name) {
        guest.Call("glBindVertexArrayOES", {name});
        int bound = -1;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound);
        return static_cast<std::uint32_t>(bound) == name &&
               guest.Call("glIsVertexArrayOES", {name}) == GL_TRUE;
    };
    Check(binds(one) && binds(two), "bind each of them");
    guest.Call("glDeleteVertexArraysOES", {1, guest.Put(0, two)});
    int bound = -1;
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound);
    Check(bound == 0 && guest.Call("glIsVertexArrayOES", {two}) == GL_FALSE &&
              guest.Call("glIsVertexArrayOES", {one}) == GL_TRUE,
          "delete one and keep the other");
    guest.Call("glDeleteVertexArraysOES", {1, guest.Put(0, one)});
    Check(guest.Call("glIsVertexArrayOES", {one}) == GL_FALSE && glGetError() == GL_NO_ERROR,
          "and then that one");
    return true;
}

// Two of these objects keep the arrays they were given.
bool DrawsTwoOesVertexArrays(Guest& guest) {
    const std::uint32_t objects[2] = {guest.Name("glGenVertexArraysOES"),
                                      guest.Name("glGenVertexArraysOES")};
    const std::uint32_t buffers[2] = {guest.Name("glGenBuffers"), guest.Name("glGenBuffers")};
    const std::uint32_t corners[2] = {guest.Put(0x300, Triangle{}), guest.Put(0x340, Point{})};
    for (int i = 0; i < 2; ++i) {
        guest.Call("glBindVertexArrayOES", {objects[i]});
        guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, buffers[i]});
        guest.Call("glBufferData", {GL_ARRAY_BUFFER, sizeof(Triangle), corners[i], GL_STATIC_DRAW});
        guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, 0});
        guest.Call("glEnableVertexAttribArray", {0});
    }
    std::string drawn;
    for (const int i : {0, 1, 0}) {
        guest.Call("glBindVertexArrayOES", {objects[i]});
        Clear();
        guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
        drawn += Drawn() ? 'y' : 'n';
    }
    guest.Call("glBindVertexArrayOES", {0});
    guest.Call("glBindBuffer", {GL_ARRAY_BUFFER, 0});
    for (int i = 0; i < 2; ++i) {
        guest.Call("glDeleteVertexArraysOES", {1, guest.Put(0, objects[i])});
        guest.Call("glDeleteBuffers", {1, guest.Put(0, buffers[i])});
    }
    return drawn == "yny";
}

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
    const EGLint older_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLContext older = eglCreateContext(display, config, EGL_NO_CONTEXT, older_attributes);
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
        stranger == EGL_NO_CONTEXT || older == EGL_NO_CONTEXT ||
        fixed_surface == EGL_NO_SURFACE || fixed == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, first)) {
        printf("no contexts for GLES 3, 2 and 1\n");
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
    printf("framebuffer objects through both sets of names\n");
    Check(FramebufferThroughNames(guest, true),
          "create one through the OES names in a GLES 1.x context");
    Check(FramebufferThroughNames(guest, false),
          "create one through the core names in a GLES 1.x context");
    eglMakeCurrent(display, surface, surface, first);
    Check(FramebufferThroughNames(guest, true),
          "create one through the OES names in a GLES 3 context");
    Check(FramebufferThroughNames(guest, false),
          "create one through the core names in a GLES 3 context");

    if (CheckOesVertexArrays(guest, "GLES 3")) {
        Check(DrawsTwoOesVertexArrays(guest), "draw what each of two was given");
    }
    eglMakeCurrent(display, surface, surface, older);
    if (CheckOesVertexArrays(guest, "GLES 2")) {
        glUseProgram(Program());
        Check(DrawsTwoOesVertexArrays(guest), "draw what each of two was given");
    }
    eglMakeCurrent(display, fixed_surface, fixed_surface, fixed);
    CheckOesVertexArrays(guest, "GLES 1.x");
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

    printf("a program from its binary\n");
    const GLuint cached = Program();
    int cached_size = 0;
    int formats = 0;
    glGetProgramiv(cached, GL_PROGRAM_BINARY_LENGTH, &cached_size);
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
    // kDataSize leaves this much behind the values of the other checks.
    if (formats > 0 && cached_size > 0 && cached_size <= 0x8000) {
        int current = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current);
        for (const std::string suffix : {"", "OES"}) {
            struct {
                int length = 0;
                std::uint32_t format = 0;
            } info;
            const std::uint32_t out = guest.Put(0x700, info);
            const std::uint32_t binary = kData + 0x8000;
            memset(guest.Host(binary), 0, 0x8000);
            guest.Call(("glGetProgramBinary" + suffix).c_str(),
                       {cached, static_cast<std::uint32_t>(cached_size), out, out + 4, binary});
            memcpy(&info, guest.Host(out), sizeof(info));
            const GLuint loaded = glCreateProgram();
            guest.Call(("glProgramBinary" + suffix).c_str(),
                       {loaded, info.format, binary, static_cast<std::uint32_t>(info.length)});
            int linked = 0;
            glGetProgramiv(loaded, GL_LINK_STATUS, &linked);
            Clear();
            glUseProgram(loaded);
            guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
            Check(info.length > 0 && linked != 0 && Drawn() && glGetError() == GL_NO_ERROR,
                  suffix.empty() ? "is linked and drawn" : "also through the OES names");
            // All zeros, as a cache saved through empty stubs holds.
            memset(guest.Host(binary), 0, 0x8000);
            guest.Call(("glProgramBinary" + suffix).c_str(),
                       {loaded, info.format, binary, static_cast<std::uint32_t>(info.length)});
            glGetProgramiv(loaded, GL_LINK_STATUS, &linked);
            Check(linked == 0, "an empty one is refused");
            glUseProgram(static_cast<GLuint>(current));
            while (glGetError() != GL_NO_ERROR) {
            }
        }
    } else {
        printf("  skipped: %d formats, %d bytes\n", formats, cached_size);
    }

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
    enter(stranger);
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");
    enter(first);
    Check(glGetError() == GL_NO_ERROR, "in neither context");

    printf("a GLES 1 draw with two texture units\n");
    eglMakeCurrent(display, fixed_surface, fixed_surface, fixed);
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
