// Checks armbat::MatchUniformPrecision against the device's own GLES driver in a
// pbuffer context. Runs on the device, because the point is what a real driver
// refuses, and what the program and its shaders look like to the guest after the
// match: the shaders are shared objects, so other programs must still see the
// source the guest gave them.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>

#include <string>

#include "armbat/hle.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

// The pair N.O.V.A. 3 ships, reduced. Both stages read WaveTime, so the driver
// has to reconcile the two declarations.
const char* const kVertexHigh =
    "uniform highp float WaveTime;\n"
    "attribute vec4 position;\n"
    "void main() { gl_Position = position * WaveTime; }\n";
const char* const kFragmentLow =
    "precision mediump float;\n"
    "uniform lowp float WaveTime;\n"
    "void main() { gl_FragColor = vec4(WaveTime); }\n";
// Agrees with the fragment shader as shipped, so a program built from the two
// links only while that shader carries the guest's source.
const char* const kVertexLow =
    "uniform lowp float WaveTime;\n"
    "attribute vec4 position;\n"
    "void main() { gl_Position = position * WaveTime; }\n";

GLuint Compile(GLenum type, const char* text) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    return shader;
}

bool Compiled(GLuint shader) {
    GLint status = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &status);
    return status != 0;
}

GLuint Program(GLuint vertex, GLuint fragment) {
    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glBindAttribLocation(program, 0, "position");
    return program;
}

bool Linked(GLuint program) {
    GLint status = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &status);
    return status != 0;
}

std::string SourceOf(GLuint shader) {
    GLint length = 0;
    glGetShaderiv(shader, GL_SHADER_SOURCE_LENGTH, &length);
    std::string text(length > 0 ? static_cast<std::size_t>(length) : 0, '\0');
    GLsizei written = 0;
    glGetShaderSource(shader, length, &written, text.data());
    text.resize(written > 0 ? static_cast<std::size_t>(written) : 0);
    return text;
}

// What the HLE glLinkProgram does: the guest's link, then the match.
void GuestLink(GLuint program) {
    glLinkProgram(program);
    armbat::MatchUniformPrecision(program, glLinkProgram);
}

// Draws a triangle over the whole surface and reads the centre back. WaveTime
// scales the position, which the divide by w cancels, and is the colour.
int DrawnRed(GLuint program, float wave_time) {
    static const GLfloat kTriangle[] = {-1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1};
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(program);
    glUniform1f(glGetUniformLocation(program, "WaveTime"), wave_time);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 0, kTriangle);
    glEnableVertexAttribArray(0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    unsigned char pixel[4] = {};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    glUseProgram(0);
    return pixel[0];
}

}  // namespace

int main() {
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                        EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    const EGLint surface_attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglInitialize(display, nullptr, nullptr) ||
        !eglChooseConfig(display, config_attributes, &config, 1, &configs) || configs == 0) {
        printf("no EGL config for a pbuffer\n");
        return 2;
    }
    const EGLSurface surface = eglCreatePbufferSurface(display, config, surface_attributes);
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, context)) {
        printf("no GLES 2 context\n");
        return 2;
    }
    printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));

    const GLuint vertex_high = Compile(GL_VERTEX_SHADER, kVertexHigh);
    const GLuint vertex_low = Compile(GL_VERTEX_SHADER, kVertexLow);
    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, kFragmentLow);
    if (!Compiled(vertex_high) || !Compiled(vertex_low) || !Compiled(fragment)) {
        printf("the test shaders do not compile\n");
        return 2;
    }

    const GLuint mismatched = Program(vertex_high, fragment);
    glLinkProgram(mismatched);
    if (Linked(mismatched)) {
        printf("SKIP: this driver links the pair as shipped, so there is nothing to match\n");
        return 0;
    }

    printf("the guest's link is refused, then matched\n");
    armbat::MatchUniformPrecision(mismatched, glLinkProgram);
    Check(Linked(mismatched), "the program links");
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");

    printf("the shaders afterwards\n");
    Check(SourceOf(vertex_high) == kVertexHigh, "the vertex shader has the guest's source");
    Check(SourceOf(fragment) == kFragmentLow, "the fragment shader has the guest's source");
    Check(Compiled(vertex_high) && Compiled(fragment), "both are compiled");
    const GLuint agreeing = Program(vertex_low, fragment);
    glLinkProgram(agreeing);
    Check(Linked(agreeing), "another program sharing the fragment shader links as shipped");

    printf("the matched program keeps its executable\n");
    const int red = DrawnRed(mismatched, 0.5f);
    printf("  centre red %d\n", red);
    Check(red >= 126 && red <= 129, "it draws with WaveTime in both stages");

    printf("the guest links the program again\n");
    GuestLink(mismatched);
    Check(Linked(mismatched), "the program links");
    Check(SourceOf(fragment) == kFragmentLow, "the fragment shader still has the guest's source");
    Check(glGetError() == GL_NO_ERROR, "no GL error is left for the guest");

    glDeleteProgram(agreeing);
    glDeleteProgram(mismatched);
    glDeleteShader(vertex_high);
    glDeleteShader(vertex_low);
    glDeleteShader(fragment);
    eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(display, context);
    eglDestroySurface(display, surface);
    eglTerminate(display);
    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
