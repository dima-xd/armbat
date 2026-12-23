// Checks that the output effects still show the application's frame after its GL
// context is replaced, against the device's own driver in pbuffer contexts. A
// GLSurfaceView replaces it whenever it comes back from another activity, on a
// new thread.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>

#include <initializer_list>
#include <thread>

#include "armbat/image_enhance.h"

namespace {

constexpr int kSize = 64;

GLuint Shader(GLenum type, const char* source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    return shader;
}

// A program of the application's own, left in use the way a game leaves one.
void UseBlueProgram() {
    const GLuint program = glCreateProgram();
    glAttachShader(program, Shader(GL_VERTEX_SHADER,
                                   "attribute vec4 position;\n"
                                   "void main() { gl_Position = position; }\n"));
    glAttachShader(program, Shader(GL_FRAGMENT_SHADER,
                                   "void main() { gl_FragColor = vec4(0.0, 0.0, 1.0, 1.0); }\n"));
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    glUseProgram(program);
}

// Presents two green frames in a context of its own, and answers whether the
// window shows the second one, which is the first to go through the effect.
bool ShowsItsFrame() {
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(display, nullptr, nullptr);
    const EGLint wanted[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                             EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                             EGL_BLUE_SIZE, 8, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    eglChooseConfig(display, wanted, &config, 1, &count);
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    const EGLint size[] = {EGL_WIDTH, kSize, EGL_HEIGHT, kSize, EGL_NONE};
    const EGLSurface surface = eglCreatePbufferSurface(display, config, size);
    if (eglMakeCurrent(display, surface, surface, context) == EGL_FALSE) {
        printf("  no context: 0x%x\n", static_cast<unsigned>(eglGetError()));
        return false;
    }
    UseBlueProgram();
    glClearColor(0, 1, 0, 1);
    for (int frame = 0; frame < 2; ++frame) {
        glViewport(0, 0, kSize, kSize);
        glClear(GL_COLOR_BUFFER_BIT);
        armbat::image::PresentNow();
    }
    GLint bound = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
    const bool taken_over = armbat::image::IsInternalFramebuffer(static_cast<unsigned>(bound));
    unsigned char pixel[4] = {};
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(kSize / 2, kSize / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    printf("  window: %d %d %d%s\n", pixel[0], pixel[1], pixel[2],
           taken_over ? "" : ", not taken over");
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(display, surface);
    eglDestroyContext(display, context);
    return taken_over && pixel[0] < 8 && pixel[1] > 247 && pixel[2] < 8;
}

}  // namespace

int main() {
    int failures = 0;
    for (const auto mode : {armbat::image::Mode::Sharpen, armbat::image::Mode::Smaa}) {
        armbat::image::Configure(static_cast<int>(mode));
        for (const char* const which : {"first", "second"}) {
            bool shown = false;
            std::thread([&shown] { shown = ShowsItsFrame(); }).join();
            printf("  %s mode %d, %s context\n", shown ? "ok  " : "FAIL", static_cast<int>(mode),
                   which);
            failures += shown ? 0 : 1;
        }
    }
    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
