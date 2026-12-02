#include "second_screen.h"

#include <SDL3/SDL.h>
#include <glad/gl.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>

#ifdef SDL_PLATFORM_ANDROID
#include <EGL/egl.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#endif

namespace mino::second_screen {
namespace {

// ------------------------------------------------------------- blitter ----
// GL objects for drawTextureRect, owned by the context that created them.
struct Blitter {
    const void *context = nullptr;
    GLuint program = 0, vao = 0;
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
    const void *context = SDL_GL_GetCurrentContext();
    if (blitter.context == context && blitter.program)
        return true;
    // Names from a replaced context are already gone; just forget them.
    blitter = {};
    const char *version = reinterpret_cast<const char *>(glGetString(GL_VERSION));
    const bool es = version && std::strstr(version, "OpenGL ES");
    const char *header = es ? "#version 300 es\nprecision mediump float;\n" : "#version 330 core\n";
    const std::string vs = std::string(header) + R"(
uniform vec4 uRect; // left, bottom, width, height in clip space
out vec2 vUV;
void main() {
    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));
    vUV = c;
    gl_Position = vec4(uRect.xy + c * uRect.zw, 0.0, 1.0);
}
)";
    const std::string fs = std::string(header) + R"(
uniform sampler2D uTex;
in vec2 vUV;
out vec4 color;
void main() { color = vec4(texture(uTex, vUV).rgb, 1.0); }
)";
    GLuint v = compile(GL_VERTEX_SHADER, vs.c_str()), f = compile(GL_FRAGMENT_SHADER, fs.c_str());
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

std::mutex lock; // guards the platform state and touches below
std::vector<Touch> touches;

#ifdef SDL_PLATFORM_ANDROID
// ------------------------------------------------------------ Android ----
ANativeWindow *window = nullptr; // the Presentation's surface, if any
EGLDisplay surfaceDisplay = EGL_NO_DISPLAY;
EGLSurface surface = EGL_NO_SURFACE; // EGL surface created for window
EGLint surfaceConfigId = 0;
ANativeWindow *failedWindow = nullptr; // don't retry a window EGL refused
int windowWidth = 0, windowHeight = 0;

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
#else
// ------------------------------------------------------------ desktop ----
SDL_Window *mainWindow = nullptr, *desktopWindow = nullptr;
#endif

} // namespace

#ifdef SDL_PLATFORM_ANDROID

void initDesktop(SDL_Window *) {}
void shutdownDesktop() {}

bool available() {
    std::lock_guard<std::mutex> guard(lock);
    return window != nullptr && window != failedWindow;
}

bool size(int *width, int *height) {
    std::lock_guard<std::mutex> guard(lock);
    if (!window || window == failedWindow || windowWidth <= 0 || windowHeight <= 0)
        return false;
    *width = windowWidth;
    *height = windowHeight;
    return true;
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

#else

void initDesktop(SDL_Window *main) {
    const char *spec = SDL_getenv("MINO_SECOND_SCREEN");
    int w = 0, h = 0;
    if (!spec || SDL_sscanf(spec, "%dx%d", &w, &h) != 2 || w <= 0 || h <= 0)
        return;
    mainWindow = main;
    desktopWindow = SDL_CreateWindow("Second screen", w, h, SDL_WINDOW_OPENGL);
    if (!desktopWindow)
        SDL_Log("second screen window: %s", SDL_GetError());
}

void shutdownDesktop() {
    if (desktopWindow)
        SDL_DestroyWindow(desktopWindow);
    desktopWindow = nullptr;
}

bool available() {
    return desktopWindow != nullptr;
}

bool size(int *width, int *height) {
    return desktopWindow && SDL_GetWindowSizeInPixels(desktopWindow, width, height);
}

bool present(const std::function<void(int, int)> &draw) {
    SDL_GLContext context = SDL_GL_GetCurrentContext();
    int w = 0, h = 0;
    if (!desktopWindow || !context || !size(&w, &h) || !SDL_GL_MakeCurrent(desktopWindow, context))
        return false;
    GLint framebuffer = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    draw(w, h);
    SDL_GL_SwapWindow(desktopWindow);
    SDL_GL_MakeCurrent(mainWindow, context);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    return true;
}

#endif

std::vector<Touch> takeTouches() {
    std::lock_guard<std::mutex> guard(lock);
    std::vector<Touch> out;
    out.swap(touches);
    return out;
}

void drawTextureRect(unsigned texture, int width, int height, int x, int y, int w, int h) {
    if (!texture || width <= 0 || height <= 0 || w <= 0 || h <= 0 || !prepareBlitter())
        return;
    const float left = 2.f * x / width - 1.f, bottom = 1.f - 2.f * (y + h) / height;
    GLint program = 0, vao = 0, active = 0, bound = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glUseProgram(blitter.program);
    glUniform4f(blitter.rect, left, bottom, 2.f * w / width, 2.f * h / height);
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

#ifdef SDL_PLATFORM_ANDROID
using namespace mino::second_screen;

extern "C" JNIEXPORT void JNICALL
Java_org_minotaurport_collection_SecondScreen_nativeSurfaceChanged(JNIEnv *env, jclass,
                                                                   jobject javaSurface, jint width,
                                                                   jint height) {
    ANativeWindow *next = javaSurface ? ANativeWindow_fromSurface(env, javaSurface) : nullptr;
    std::lock_guard<std::mutex> guard(lock);
    windowWidth = width;
    windowHeight = height;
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
#endif
