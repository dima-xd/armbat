// Checks that the GLES handlers take a draw's buffers and arrays from the
// driver, against the device's own one in a pbuffer context. Each case is a draw
// every device makes and a record of the guest's own calls gets wrong: the
// element buffer belongs to the bound vertex array object, the array buffer to
// the current context, and an enabled array the program has no attribute for is
// never read.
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

    const void* Host(std::uint32_t address) const { return arena_.Ptr(address); }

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

GLuint Program() {
    const char* const vertex =
        "attribute vec4 position;\nvoid main() { gl_Position = position; }\n";
    const char* const fragment = "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
    const GLuint program = glCreateProgram();
    for (const auto& [type, text] : {std::pair{GL_VERTEX_SHADER, vertex},
                                     std::pair{GL_FRAGMENT_SHADER, fragment}}) {
        const GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &text, nullptr);
        glCompileShader(shader);
        glAttachShader(program, shader);
    }
    glBindAttribLocation(program, 0, "position");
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

struct Triangle {
    float corners[9] = {-1, -1, 0, 3, -1, 0, -1, 3, 0};
};
// Three indices the draw must not use, then the triangle's.
struct Indices {
    std::uint16_t values[6] = {0, 0, 0, 0, 1, 2};
};

}  // namespace

int main() {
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
    if (surface == EGL_NO_SURFACE || first == EGL_NO_CONTEXT || second == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, first)) {
        printf("no GLES 3 context\n");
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
    void* pointer = nullptr;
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

    printf("a client array the draw reads past its mapping\n");
    Clear();
    const std::uint64_t rejected = armbat::GraphicsRejectedBuffers();
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, kData + kDataSize - 12});
    guest.Call("glDrawArrays", {GL_TRIANGLES, 0, 3});
    Check(armbat::GraphicsRejectedBuffers() == rejected + 1 && !Drawn(), "is still refused");
    guest.Call("glVertexAttribPointer", {0, 3, GL_FLOAT, 0, 0, kUnmapped});
    Check(armbat::GraphicsRejectedBuffers() == rejected + 2, "and so is an unmapped pointer");
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");

    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglTerminate(display);
    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
