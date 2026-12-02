#include "second_screen.h"

#include <SDL3/SDL.h>

#ifdef SDL_PLATFORM_ANDROID
#include <EGL/egl.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <glad/gl.h>
#include <jni.h>

#include <algorithm>
#include <mutex>

namespace mino::second_screen {
namespace {

std::mutex lock;                 // guards everything below
ANativeWindow *window = nullptr; // the Presentation's surface, if any
EGLDisplay surfaceDisplay = EGL_NO_DISPLAY;
EGLSurface surface = EGL_NO_SURFACE; // EGL surface created for window
EGLint surfaceConfigId = 0;
ANativeWindow *failedWindow = nullptr; // don't retry a window EGL refused
std::vector<Touch> touches;

void destroySurfaceLocked() {
    // The surface is only current inside present(), which holds the lock, so
    // it is never current on any thread here.
    if (surface != EGL_NO_SURFACE)
        eglDestroySurface(surfaceDisplay, surface);
    surface = EGL_NO_SURFACE;
    surfaceDisplay = EGL_NO_DISPLAY;
    surfaceConfigId = 0;
}

void releaseWindowLocked() {
    destroySurfaceLocked();
    if (window)
        ANativeWindow_release(window);
    window = nullptr;
    failedWindow = nullptr;
    touches.clear();
}

bool configFor(EGLDisplay display, EGLContext context, EGLConfig *config, EGLint *id) {
    if (!eglQueryContext(display, context, EGL_CONFIG_ID, id))
        return false;
    const EGLint attributes[] = {EGL_CONFIG_ID, *id, EGL_NONE};
    EGLint count = 0;
    return eglChooseConfig(display, attributes, config, 1, &count) && count == 1;
}

// GL objects for drawTextureFit, owned by the context that created them.
struct Blitter {
    EGLContext context = EGL_NO_CONTEXT;
    GLuint program = 0, vao = 0, buffer = 0;
    GLint rect = -1, sampler = -1;
} blitter;

GLuint compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof log, nullptr, log);
        SDL_Log("second screen shader: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

bool prepareBlitter() {
    EGLContext context = eglGetCurrentContext();
    if (blitter.context == context && blitter.program)
        return true;
    // Names from a replaced context are already gone; just forget them.
    blitter = {};
    static const char *vs = R"(#version 300 es
uniform vec4 uRect; // x, y, w, h in clip space
out vec2 vUV;
void main() {
    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    vUV = c;
    gl_Position = vec4(uRect.xy + c * uRect.zw, 0.0, 1.0);
}
)";
    static const char *fs = R"(#version 300 es
precision mediump float;
uniform sampler2D uTex;
in vec2 vUV;
out vec4 color;
void main() { color = vec4(texture(uTex, vUV).rgb, 1.0); }
)";
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f)
        return false;
    GLuint program = glCreateProgram();
    glAttachShader(program, v);
    glAttachShader(program, f);
    glLinkProgram(program);
    glDeleteShader(v);
    glDeleteShader(f);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        glDeleteProgram(program);
        return false;
    }
    blitter.context = context;
    blitter.program = program;
    blitter.rect = glGetUniformLocation(program, "uRect");
    blitter.sampler = glGetUniformLocation(program, "uTex");
    glGenVertexArrays(1, &blitter.vao);
    return true;
}

} // namespace

bool available() {
    std::lock_guard<std::mutex> guard(lock);
    return window != nullptr && window != failedWindow;
}

bool present(const std::function<void(int, int)> &draw) {
    std::lock_guard<std::mutex> guard(lock);
    if (!window || window == failedWindow)
        return false;
    EGLDisplay display = eglGetCurrentDisplay();
    EGLContext context = eglGetCurrentContext();
    if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT)
        return false;
    EGLConfig config = nullptr;
    EGLint configId = 0;
    if (!configFor(display, context, &config, &configId))
        return false;
    if (surface != EGL_NO_SURFACE && (surfaceDisplay != display || surfaceConfigId != configId))
        destroySurfaceLocked();
    if (surface == EGL_NO_SURFACE) {
        EGLint format = 0;
        if (eglGetConfigAttrib(display, config, EGL_NATIVE_VISUAL_ID, &format))
            ANativeWindow_setBuffersGeometry(window, 0, 0, format);
        surface = eglCreateWindowSurface(display, config, window, nullptr);
        if (surface == EGL_NO_SURFACE) {
            SDL_Log("second screen: eglCreateWindowSurface failed (0x%x)", eglGetError());
            failedWindow = window;
            return false;
        }
        surfaceDisplay = display;
        surfaceConfigId = configId;
        SDL_Log("second screen: surface ready");
    }

    EGLSurface mainDraw = eglGetCurrentSurface(EGL_DRAW);
    EGLSurface mainRead = eglGetCurrentSurface(EGL_READ);
    if (!eglMakeCurrent(display, surface, surface, context)) {
        SDL_Log("second screen: eglMakeCurrent failed (0x%x)", eglGetError());
        destroySurfaceLocked();
        failedWindow = window;
        eglMakeCurrent(display, mainDraw, mainRead, context);
        return false;
    }
    // Never let the second screen's vsync hold up the main one.
    eglSwapInterval(display, 0);

    EGLint w = 0, h = 0;
    eglQuerySurface(display, surface, EGL_WIDTH, &w);
    eglQuerySurface(display, surface, EGL_HEIGHT, &h);
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    draw(w, h);
    eglSwapBuffers(display, surface);

    eglMakeCurrent(display, mainDraw, mainRead, context);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    return true;
}

std::vector<Touch> takeTouches() {
    std::lock_guard<std::mutex> guard(lock);
    std::vector<Touch> out;
    out.swap(touches);
    return out;
}

void drawTextureFit(unsigned texture, int textureW, int textureH, int width, int height) {
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!texture || textureW <= 0 || textureH <= 0 || width <= 0 || height <= 0 ||
        !prepareBlitter())
        return;
    const float scale = std::min(float(width) / textureW, float(height) / textureH);
    const float w = 2.f * textureW * scale / width, h = 2.f * textureH * scale / height;
    GLint program = 0, vao = 0, active = 0, bound = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glUseProgram(blitter.program);
    glUniform4f(blitter.rect, -w / 2, -h / 2, w, h);
    glUniform1i(blitter.sampler, 0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindVertexArray(blitter.vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(vao);
    glBindTexture(GL_TEXTURE_2D, bound);
    glActiveTexture(active);
    glUseProgram(program);
}

} // namespace mino::second_screen

using namespace mino::second_screen;

extern "C" JNIEXPORT void JNICALL
Java_org_minotaurport_collection_SecondScreen_nativeSurfaceChanged(JNIEnv *env, jclass,
                                                                   jobject javaSurface, jint,
                                                                   jint) {
    ANativeWindow *next = javaSurface ? ANativeWindow_fromSurface(env, javaSurface) : nullptr;
    std::lock_guard<std::mutex> guard(lock);
    if (next && next == window) {
        ANativeWindow_release(next); // same surface, new size: EGL follows it
        return;
    }
    releaseWindowLocked();
    window = next;
}

extern "C" JNIEXPORT void JNICALL
Java_org_minotaurport_collection_SecondScreen_nativeSurfaceDestroyed(JNIEnv *, jclass) {
    // Holding the lock means no frame is using the surface; once this returns
    // Android may free it.
    std::lock_guard<std::mutex> guard(lock);
    releaseWindowLocked();
}

extern "C" JNIEXPORT void JNICALL Java_org_minotaurport_collection_SecondScreen_nativeTouch(
    JNIEnv *, jclass, jint phase, jint id, jfloat x, jfloat y) {
    std::lock_guard<std::mutex> guard(lock);
    if (touches.size() < 256)
        touches.push_back({Touch::Phase(std::clamp(int(phase), 0, 2)), int(id),
                           std::clamp(float(x), 0.f, 1.f), std::clamp(float(y), 0.f, 1.f)});
}

#else

namespace mino::second_screen {
bool available() {
    return false;
}
bool present(const std::function<void(int, int)> &) {
    return false;
}
std::vector<Touch> takeTouches() {
    return {};
}
void drawTextureFit(unsigned, int, int, int, int) {}
} // namespace mino::second_screen

#endif
