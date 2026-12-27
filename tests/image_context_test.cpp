// Checks that the output effects still show the application's frame after its GL
// context is replaced or moves to another thread, against the device's own driver
// in pbuffer contexts. A GLSurfaceView replaces it whenever it comes back from
// another activity.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>

#include <initializer_list>
#include <thread>

#include "armbat/image_enhance.h"

namespace {

constexpr int kSize = 64;

int g_failures = 0;

void Report(bool shown, const char* what) {
    printf("  %s %s\n", shown ? "ok  " : "FAIL", what);
    g_failures += shown ? 0 : 1;
}

template <typename Body>
void OnNewThread(Body body) {
    std::thread(body).join();
}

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

// A context and its window, which any thread can make current.
class Context {
public:
    Context() {
        eglInitialize(display_, nullptr, nullptr);
        const EGLint wanted[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_SURFACE_TYPE,
                                 EGL_PBUFFER_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                 EGL_BLUE_SIZE, 8, EGL_NONE};
        EGLConfig config = nullptr;
        EGLint count = 0;
        eglChooseConfig(display_, wanted, &config, 1, &count);
        const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
        context_ = eglCreateContext(display_, config, EGL_NO_CONTEXT, version);
        const EGLint size[] = {EGL_WIDTH, kSize, EGL_HEIGHT, kSize, EGL_NONE};
        surface_ = eglCreatePbufferSurface(display_, config, size);
        Enter();
        UseBlueProgram();
        Leave();
    }

    ~Context() {
        eglDestroySurface(display_, surface_);
        eglDestroyContext(display_, context_);
    }

    void Enter() {
        if (eglMakeCurrent(display_, surface_, surface_, context_) == EGL_FALSE) {
            printf("  no context: 0x%x\n", static_cast<unsigned>(eglGetError()));
        }
    }

    void Leave() { eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT); }

    EGLContext handle() const { return context_; }

private:
    const EGLDisplay display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLContext context_ = EGL_NO_CONTEXT;
    EGLSurface surface_ = EGL_NO_SURFACE;
};

void Draw(bool red) {
    glViewport(0, 0, kSize, kSize);
    glClearColor(red ? 1 : 0, red ? 0 : 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    armbat::image::PresentNow();
}

// Whether the window of the current context shows the last frame, and the next
// one goes through the effect again.
bool Shows(bool red) {
    GLint bound = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
    const bool taken_over = armbat::image::IsInternalFramebuffer(static_cast<unsigned>(bound));
    unsigned char pixel[4] = {};
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(kSize / 2, kSize / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(bound));
    printf("  window: %d %d %d%s\n", pixel[0], pixel[1], pixel[2],
           taken_over ? "" : ", not taken over");
    return taken_over && (red ? pixel[0] > 247 && pixel[1] < 8 : pixel[0] < 8 && pixel[1] > 247) &&
           pixel[2] < 8;
}

// The first frame has the window taken over, the second goes through the effect.
bool ShowsNewWindow() {
    Draw(false);
    Draw(false);
    return Shows(false);
}

void NewThreadEachTime() {
    for (const char* const what : {"first context", "second context, on a new thread"}) {
        OnNewThread([what] {
            Context context;
            context.Enter();
            Report(ShowsNewWindow(), what);
            context.Leave();
        });
    }
}

void SameThread() {
    OnNewThread([] {
        EGLContext last = EGL_NO_CONTEXT;
        for (int round = 0; round < 3; ++round) {
            Context context;
            context.Enter();
            armbat::image::JavaContextCreated();
            Report(ShowsNewWindow(), context.handle() == last
                                         ? "new context on the same thread, at the same address"
                                         : "new context on the same thread");
            last = context.handle();
            context.Leave();
        }
    });
}

void OtherThread() {
    Context context;
    OnNewThread([&context] {
        context.Enter();
        armbat::image::JavaContextCreated();
        Report(ShowsNewWindow(), "context before it moves");
        context.Leave();
    });
    OnNewThread([&context] {
        context.Enter();
        Draw(true);
        Report(Shows(true), "the same context on another thread");
        context.Leave();
    });
}

void OtherContextGone() {
    Context context;
    context.Enter();
    armbat::image::JavaContextCreated();
    Report(ShowsNewWindow(), "context with another one beside it");
    OnNewThread([] {
        Context other;
        other.Enter();
        armbat::image::JavaContextCreated();
        Report(ShowsNewWindow(), "the other one");
        other.Leave();
    });
    armbat::image::Forget();
    Draw(true);
    Report(Shows(true), "the first after the other one is gone");
    context.Leave();
}

}  // namespace

int main() {
    for (const auto mode : {armbat::image::Mode::Sharpen, armbat::image::Mode::Smaa}) {
        printf("mode %d\n", static_cast<int>(mode));
        armbat::image::Configure(static_cast<int>(mode));
        NewThreadEachTime();
        SameThread();
        OtherThread();
        OtherContextGone();
    }
    printf("%s (%d failures)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
