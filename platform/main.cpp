// main.cpp - application shell: window + GL context, audio device, main loop,
// lifecycle (pause/save on background), command-line tools for desktop use.
//
//   minotaur [--game ID] [--gles] [--window WxH]
//            [--set key=value]... [--screenshot out.png --frames N] [--list]
//            [--inject-touch nx,ny[@frame[+frames]]]...
//            [--inject-pad lx,ly,buttons[@frame[+frames]]]... (isolated test input)
//            [--inject-view frame[+frames]]... (physical View in collection tests)
//            [--inject-motion x,y,z] (simulated gravity in g, test only)
#include "achievements.h"
#include "bundled_assets.h"
#include "build_info.h"
#include "core_api.h"
#include "display.h"
#ifndef MINO_STANDALONE_GAME
#include "about_screen.h"
#include "launcher.h"
#include "launcher_transition.h"
#include "suspend_slots.h"
#include "ui_assets.h"
#endif
#include "input.h"
#include "second_screen.h"
#ifdef MINO_COLLECTION_TITLE
#include "collection_title.h"
#include "gameplay_widgets.h"
#include "in_game_menu.h"
#endif
#ifdef MINO_LIVE_BEZELS
#include "audio_level.h"
#include "live_bezel.h"
#include "neon_performance.h"
#endif
#include "neon/render_device.h"
#include "settings.h"
#include "submission_pacing.h"
#include "stb_image.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <glad/gl.h>
#ifdef SDL_PLATFORM_ANDROID
#include <jni.h>
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <memory>
#include <mutex>
#include <array>
#include <optional>
#include <string>
#include <vector>

using namespace mino;

namespace {

struct App;

class HostImpl : public Host {
  public:
    App *app = nullptr;
    bool injectMotion = false, injectedMotionEnabled = false;
    MotionState injectedMotion;
    std::string assetGameId, saveDirPath;
    Achievements achievements;
    std::string achievementPath, achievementGameId;
    bool achievementWritePending = false;
    void flushAchievements() {
        achievementWritePending = false;
        if (achievements.dirty() && !achievements.save(achievementPath))
            log("Achievement records could not be saved; retained for lifecycle retry.");
    }
    void unlockAchievement(const std::string &id) override {
        achievementWritePending |= achievements.unlock(achievementGameId, id);
    }

    uint32_t originalAchievementDisplayMask() const override {
        uint32_t bits = 0;
        for (unsigned n = 0; n < 32; ++n)
            if (achievements.contains(achievementGameId, "original-" + std::to_string(n)))
                bits |= uint32_t(1) << n;
        return bits;
    }

    bool readAsset(const std::string &name, std::vector<uint8_t> &out) const override {
        return readBundledAsset(assetGameId, name, out);
    }
    std::string saveDir() const override {
        return saveDirPath;
    }
    void log(const char *fmt, ...) override {
        char buf[2048];
        va_list ap;
        va_start(ap, fmt);
        SDL_vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        SDL_Log("[core] %s", buf);
    }
    std::string adaptShader(const std::string &src, int stage) const override;
    void lockAudio() override;
    void unlockAudio() override;
    void requestQuit() override;
    bool presentStartupFrame() override;
    void startupPresentationFinished() override;
    bool enableMotion(bool enabled) override;
    MotionState motion() const override;
    bool touchControlsAvailable() const override;
    bool keyboardNavigationAvailable() const override;
    std::shared_ptr<FileSelection> chooseDataFile() override;
    bool readDataFile(const std::string &, std::vector<uint8_t> &, size_t) const override;
};

struct App {
    SDL_Window *window = nullptr;
    SDL_GLContext gl = nullptr;
    SDL_AudioStream *audio = nullptr;
    std::vector<float> mixBuf;
    Display display;
#ifdef MINO_COLLECTION_TITLE
    GameplayWidgets gameplayWidgets;
    std::optional<WidgetGame> widgetGame;
    enum class GameMenuPage { Closed, Root, Options };
    GameMenuPage gameMenuPage = GameMenuPage::Closed;
    InGameMenu gameMenu;
    Display gameOptionsDisplay;
    bool gameOptionsDisplayReady = false, viewHeld = false;
    bool gameMenuMotion = false;
    int gameMenuAxis = 0;
    std::atomic_bool muteGameForMenu{false};
#endif
#ifdef MINO_LIVE_BEZELS
    LiveBezel bezel;
    AudioLevel audioLevel;
    NeonFrameTimer neonTimer;
    NeonCadence titleAssessment;
    bool titleSmokeTest = false;
    std::string neonLoadGame;
    Uint64 neonAssessmentDeadline = 0;
#endif
    Input input;
#ifndef MINO_STANDALONE_GAME
    Settings settings;
    ShellAudio shellAudio;
    bool shellAudioStream = false;
    Launcher launcher;
    LauncherTransition launchTransition;
#endif
    HostImpl host;
    Core *core = nullptr;
    bool coreReady = false;
    std::string gameId, prefDir, savesRoot;
    bool quit = false;
    bool returnRequested = false;
    bool gatePads = true; // Require neutral controls after a screen/game change.
    MappingCapture mapping;
    std::vector<std::string> resolutions;
    std::string appliedWindow;
    NativeFormat nativeFormat{0, 0, 0, 0};
    std::atomic_bool paused{false};
    bool glES = false;
    bool graphicsCheckpointed = false;
    std::atomic_bool graphicsDirty{false};
    // Second screen (AYN Thor lower display): where the game sits on it in the
    // tall split, or where the mirrored launcher sits, for mapping its touches.
    std::optional<Rect> splitBottom, mirrorBottom;
    std::array<int, 4> secondScreenKey{-1, -1, -1, -1};
};

bool HostImpl::enableMotion(bool enabled) {
    if (injectMotion) {
        injectedMotionEnabled = enabled;
        return enabled;
    }
    return app->input.enableMotion(enabled);
}
MotionState HostImpl::motion() const {
    if (injectMotion)
        return injectedMotionEnabled ? app->display.nativeMotion(injectedMotion) : MotionState{};
    return app->display.nativeMotion(app->input.motion(app->window));
}
bool HostImpl::touchControlsAvailable() const {
    int count = 0;
    auto *devices = SDL_GetTouchDevices(&count);
    SDL_free(devices);
    return count > 0 && app->input.touchEnabled();
}
bool HostImpl::presentStartupFrame() {
#ifdef MINO_LIVE_BEZELS
    if (app->display.liveBackgroundRequested()) {
        app->bezel.update(app->gameId, {}, 0, !app->settings.neonHighQuality(app->gameId));
        if (!app->coreReady && app->neonLoadGame != app->gameId && app->bezel.available()) {
            app->neonLoadGame = app->gameId;
            app->neonAssessmentDeadline = SDL_GetTicksNS() + 1000000000ull;
            app->bezel.beginCadenceAssessment();
        }
        app->display.backgroundPass(
            [this](unsigned f, int w, int h, int x, int y, int vw, int vh, int turns) {
                app->bezel.setGameplayTexture(app->display.gameplayTexture(),
                                              app->display.surface().width,
                                              app->display.surface().height);
                return app->bezel.draw(f, w, h, x, y, vw, vh, turns, true);
            });
    }
#endif
    app->display.present();
    SDL_GL_SwapWindow(app->window);
#ifdef MINO_COLLECTION_TITLE
    // Present the loading art before spending time creating its widget cache.
    if (app->widgetGame) {
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(app->window, &width, &height);
        const auto &game = app->display.viewport();
        app->gameplayWidgets.prepare(*app->widgetGame, width, height, game.x, game.y, game.w,
                                     game.h, app->display.presentationTurns());
    }
#endif
    return true;
}
void HostImpl::startupPresentationFinished() {
#ifdef MINO_LIVE_BEZELS
    app->bezel.finishCadenceAssessment();
    app->neonAssessmentDeadline = 0;
#endif
}
std::shared_ptr<FileSelection> HostImpl::chooseDataFile() {
    auto picker = std::make_shared<FileSelection>();
    auto *context = new std::shared_ptr<FileSelection>(picker);
    auto callback = [](void *user, const char *const *files, int) {
        std::unique_ptr<std::shared_ptr<FileSelection>> owner(
            static_cast<std::shared_ptr<FileSelection> *>(user));
        auto result = *owner;
        std::lock_guard<std::mutex> lock(result->mutex);
        if (files && files[0])
            result->path = files[0];
        result->done = true;
    };
    // No format filter: original banks also have extensionless generated names;
    // Android document providers likewise supply their own type metadata.
    SDL_ShowOpenFileDialog(callback, context, app->window, nullptr, 0, saveDirPath.c_str(), false);
    return picker;
}
bool HostImpl::readDataFile(const std::string &path, std::vector<uint8_t> &out,
                            size_t limit) const {
    auto *file = SDL_IOFromFile(path.c_str(), "rb");
    if (!file)
        return false;
    std::vector<uint8_t> bytes(limit + 1);
    const auto count = SDL_ReadIO(file, bytes.data(), bytes.size());
    const bool valid = count <= limit && SDL_GetIOStatus(file) != SDL_IO_STATUS_ERROR;
    SDL_CloseIO(file);
    if (!valid)
        return false;
    bytes.resize(count);
    out = std::move(bytes);
    return true;
}
std::string HostImpl::adaptShader(const std::string &src, int stage) const {
    return app->display.adaptShader(src, stage);
}
void HostImpl::lockAudio() {
    if (app->audio)
        SDL_LockAudioStream(app->audio);
}
void HostImpl::unlockAudio() {
    if (app->audio)
        SDL_UnlockAudioStream(app->audio);
}
void HostImpl::requestQuit() {
    app->returnRequested = true;
}

template <bool Shell = false>
void SDLCALL audioCallback(void *user, SDL_AudioStream *stream, int additional, int) {
    App *app = static_cast<App *>(user);
    int frames = additional / int(sizeof(float) * 2);
    if (frames <= 0)
        return;
#ifndef MINO_STANDALONE_GAME
    if constexpr (Shell) {
        std::array<float, 2048> block;
        const bool paused = app->paused;
        if (paused) {
            app->shellAudio.suspend();
            block.fill(0.f);
        }
        while (frames > 0) {
            const int count = std::min(frames, int(block.size() / 2));
            if (!paused)
                app->shellAudio.mix(block.data(), count);
            SDL_PutAudioStreamData(stream, block.data(), count * int(sizeof(float) * 2));
            frames -= count;
        }
        return;
    }
#endif
    app->mixBuf.assign(size_t(frames) * 2, 0.0f);
    if (app->core && !app->paused
#ifdef MINO_COLLECTION_TITLE
        && !app->muteGameForMenu
#endif
    )
        app->core->mixAudio(app->mixBuf.data(), frames);
#ifdef MINO_LIVE_BEZELS
    app->audioLevel.submit(app->mixBuf.data(), app->mixBuf.size());
#endif
    SDL_PutAudioStreamData(stream, app->mixBuf.data(), frames * int(sizeof(float) * 2));
}

void stopAudio(App &app) {
    if (app.audio)
        SDL_DestroyAudioStream(app.audio);
    app.audio = nullptr;
#ifndef MINO_STANDALONE_GAME
    app.shellAudioStream = false;
#endif
}

template <bool Shell = false> void startAudio(App &app) {
    SDL_AudioSpec spec{SDL_AUDIO_F32, 2, kAudioRate};
    app.audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec,
                                          audioCallback<Shell>, &app);
    if (app.audio)
        SDL_ResumeAudioStreamDevice(app.audio);
    else
        SDL_Log("no audio: %s", SDL_GetError());
#ifndef MINO_STANDALONE_GAME
    app.shellAudioStream = Shell && app.audio;
#endif
}

#ifndef MINO_STANDALONE_GAME
void applyShellAudioMode(App &app) {
    const auto mode = app.settings.get("global", "shell_audio", "full");
    app.shellAudio.setMode(mode == "off"    ? ShellAudio::Mode::Off
                           : mode == "cues" ? ShellAudio::Mode::Cues
                                            : ShellAudio::Mode::Full);
}

void startShellAudio(App &app, ShellAudio::Scene scene) {
    app.shellAudio.setScene(scene);
    if (!app.audio) {
        app.shellAudio.preload();
        app.shellAudio.reset();
        startAudio<true>(app);
    }
}
#endif

bool createContext(App &app, bool preferES) {
    auto attempt = [&](bool es) {
        SDL_GL_ResetAttributes();
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,
                            es ? SDL_GL_CONTEXT_PROFILE_ES : SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, es ? 0 : 3);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
        app.gl = SDL_GL_CreateContext(app.window);
        if (app.gl)
            app.glES = es;
        return app.gl != nullptr;
    };
    if (attempt(preferES) || attempt(!preferES)) {
        SDL_GL_MakeCurrent(app.window, app.gl);
        if (!gladLoadGL(reinterpret_cast<GLADloadfunc>(SDL_GL_GetProcAddress))) {
            SDL_Log("failed to load GL functions");
            return false;
        }
        SDL_Log("GL: %s | %s | %s", glGetString(GL_VERSION), glGetString(GL_RENDERER),
                app.glES ? "ES path" : "desktop core path");
        return true;
    }
    SDL_Log("could not create a GL context: %s", SDL_GetError());
    return false;
}

#if (defined(SDL_PLATFORM_WINDOWS) || defined(SDL_PLATFORM_MACOS) ||                               \
     defined(SDL_PLATFORM_LINUX)) &&                                                               \
    !defined(SDL_PLATFORM_ANDROID) && !defined(SDL_PLATFORM_XBOXONE) &&                            \
    !defined(SDL_PLATFORM_XBOXSERIES)
constexpr bool kDesktop = true;
#else
constexpr bool kDesktop = false;
#endif
bool HostImpl::keyboardNavigationAvailable() const {
    return kDesktop && SDL_HasKeyboard();
}
#ifndef MINO_STANDALONE_GAME
void loadMappings(App &app) {
    std::array<ControlMapping, kMaxPads> mappings{};
    for (int i = 0; i < kMaxPads; ++i)
        mappings[size_t(i)] = ControlMapping::decode(
            app.settings.get("global", "mapping" + std::to_string(i + 1), ""));
    app.input.setMappings(mappings);
    app.input.loadTiltCalibration(app.settings.get("global", "tilt_neutral", ""));
}
void refreshOptions(App &app) {
    int touches = 0;
    auto *ids = SDL_GetTouchDevices(&touches);
    SDL_free(ids);
    app.launcher.configureOptions(app.settings, kDesktop, SDL_HasMouse() || touches > 0,
                                  app.input.connectedPads(), app.resolutions);
    app.launcher.setControllerPrompts(app.input.menuPrompts(app.mapping.active() ? app.mapping.player() : -1));
}
void enumerateResolutions(App &app) {
    app.resolutions.clear();
    int count = 0;
    auto **modes = SDL_GetFullscreenDisplayModes(SDL_GetDisplayForWindow(app.window), &count);
    for (int i = 0; i < count; ++i) {
        auto name = std::to_string(modes[i]->w) + " x " + std::to_string(modes[i]->h);
        if (std::find(app.resolutions.begin(), app.resolutions.end(), name) ==
            app.resolutions.end())
            app.resolutions.push_back(name);
    }
    SDL_free(modes);
}
void applyWindow(App &app) {
    if (!kDesktop)
        return;
    const auto mode = app.settings.get("global", "window_mode", "windowed"),
               resolution = app.settings.get("global", "fullscreen_resolution", "desktop");
    auto key = mode + resolution;
    if (key == app.appliedWindow)
        return;
    bool ok = true;
    if (mode == "windowed") {
        ok = SDL_SetWindowFullscreen(app.window, false);
        int w = 0, h = 0;
        if (resolution == "desktop") {
            const auto *native = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(app.window));
            if (native) {
                w = native->w;
                h = native->h;
            }
        } else
            SDL_sscanf(resolution.c_str(), "%d x %d", &w, &h);
        if (ok && w > 0 && h > 0)
            ok = SDL_SetWindowSize(app.window, w, h);
    } else {
        const SDL_DisplayMode *chosen = nullptr;
        int count = 0;
        auto **modes = SDL_GetFullscreenDisplayModes(SDL_GetDisplayForWindow(app.window), &count);
        if (mode == "exclusive") {
            int w = 0, h = 0;
            if (resolution == "desktop") {
                auto *desktop = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(app.window));
                if (desktop) {
                    w = desktop->w;
                    h = desktop->h;
                }
            } else
                SDL_sscanf(resolution.c_str(), "%d x %d", &w, &h);
            for (int i = 0; i < count; ++i)
                if (modes[i]->w == w && modes[i]->h == h &&
                    (!chosen || modes[i]->refresh_rate > chosen->refresh_rate))
                    chosen = modes[i];
            if (!chosen)
                ok = false;
        }
        if (ok)
            ok = SDL_SetWindowFullscreenMode(app.window, chosen) &&
                 SDL_SetWindowFullscreen(app.window, true);
        SDL_free(modes);
    }
    if (!ok) {
        SDL_SetWindowFullscreen(app.window, false);
        app.settings.set("global", "window_mode", "windowed");
        app.settings.save();
        app.launcher.showMessage(
            "Display mode unavailable",
            "The display could not apply that fullscreen mode. Windowed mode has been restored.");
        app.appliedWindow = "windowed" + resolution;
    } else
        app.appliedWindow = key;
}

#endif

#ifdef MINO_STANDALONE_GAME
DisplaySettings standaloneDisplaySettings() {
    DisplaySettings defaults;
#ifdef SDL_PLATFORM_ANDROID
    defaults.orientation = Orientation::BestFit;
#else
    defaults.orientation = Orientation::Landscape;
#endif
    return defaults;
}
#endif

InputSettings gameInputSettings(const App &app) {
#ifdef MINO_STANDALONE_GAME
    return {};
#else
    return app.settings.input(app.gameId);
#endif
}

void applyOrientation(App &app) {
#ifdef MINO_STANDALONE_GAME
    const char *hint =
        orientationHint(standaloneDisplaySettings().orientation, false, app.core->nativeFormat());
#else
    const bool shell = app.core == &app.launcher || app.gameId == "title";
    const auto ds = app.settings.display(shell ? "global" : app.gameId);
    const char *hint = orientationHint(ds.orientation, shell, app.core->nativeFormat());
#endif
    SDL_SetHint(SDL_HINT_ORIENTATIONS, hint);
#ifdef SDL_PLATFORM_ANDROID
    // Changing SDL's hint alone does not update an existing Android window.
    if (app.window) {
        auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
        jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (env && activity) {
            jclass cls = env->GetObjectClass(activity);
            jmethodID method =
                env->GetMethodID(cls, "setOrientationBis", "(IIZLjava/lang/String;)V");
            jstring value = env->NewStringUTF(hint);
            if (method)
                env->CallVoidMethod(activity, method, 0, 0, JNI_TRUE, value);
            if (env->ExceptionCheck()) {
                env->ExceptionDescribe();
                env->ExceptionClear();
                SDL_Log("Android orientation request failed");
            }
            env->DeleteLocalRef(value);
            env->DeleteLocalRef(cls);
        }
        if (env && activity)
            env->DeleteLocalRef(activity);
    }
#endif
}

#ifndef MINO_STANDALONE_GAME
DisplaySettings shellDisplaySettings(DisplaySettings ds) {
    ds.aspect = AspectMode::IPad;
    ds.screenMode = ScreenMode::HiRes;
    ds.backdrop = Backdrop::Minorola;
    ds.backdropColour = 0;
    ds.scale = ScaleMode::Fit;
    ds.internalScale = 0;
    ds.filter = Filter::Bilinear;
    return ds;
}
#endif
#ifdef MINO_COLLECTION_TITLE
using GameMenuPage = App::GameMenuPage;

bool inGameMenu(const App &app) {
    return app.gameMenuPage != GameMenuPage::Closed;
}
bool inGameOptions(const App &app) {
    return app.gameMenuPage == GameMenuPage::Options;
}

bool configureGameOptions(App &app) {
    if (!app.gameOptionsDisplayReady) {
        if (!app.gameOptionsDisplay.init(app.glES))
            return false;
        app.gameOptionsDisplayReady = true;
    }
    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(app.window, &width, &height);
    const auto settings = shellDisplaySettings(app.settings.display("global"));
    app.launcher.setPortrait(portraitLauncher(settings.orientation, width, height));
    app.launcher.configureDisplay(app.gameOptionsDisplay, width, height, settings);
    app.launcher.resize(app.gameOptionsDisplay.surface());
    return true;
}
#endif
// ------------------------------------------------- second screen ------
// On a dual-screen device (AYN Thor) the lower display shows, during play,
// either live stats over the LiveSynth light show, or the lower half of a
// tall game split across both screens. Menus are mirrored there.
enum class DualMode { Off, Stats, Split };

DualMode dualMode(const App &app) {
#ifdef MINO_STANDALONE_GAME
    (void)app;
    return DualMode::Split;
#else
    const auto mode = app.settings.get("global", "dual_screen", "stats");
    return mode == "off" ? DualMode::Off : mode == "split" ? DualMode::Split : DualMode::Stats;
#endif
}

bool gameActive(const App &app) {
#ifdef MINO_STANDALONE_GAME
    return app.core != nullptr;
#else
    return app.core && app.core != &app.launcher && app.gameId != "title";
#endif
}

bool statsOnSecondScreen(const App &app) {
    return app.splitBottom == std::nullopt && dualMode(app) == DualMode::Stats && gameActive(app) &&
           second_screen::available();
}

// Top-screen game rectangle for the tall split (portrait games only). The game
// is as large as the narrower screen allows and centred on the pair of
// screens; the bottom screen shows the rest of it.
std::optional<Rect> splitView(App &app, int width, int height, NativeFormat native,
                              const DisplaySettings &settings) {
    app.splitBottom.reset();
    int bw = 0, bh = 0;
    if (dualMode(app) != DualMode::Split || !gameActive(app) || !second_screen::size(&bw, &bh))
        return {};
    const auto base = displayLayout(width, height, native, settings);
    if (base.turns != 0 || base.view.w >= base.view.h)
        return {};
    const double aspect = double(base.view.w) / base.view.h;
    const int total = height + bh;
    const int gh = std::min(total, int(std::min(width, bw) / aspect));
    const int gw = int(std::lround(gh * aspect));
    const int top = (total - gh) / 2;
    if (top + gh <= height)
        return {}; // the game would not reach the second screen
    app.splitBottom = Rect{(bw - gw) / 2, top - height, gw, gh};
    return Rect{(width - gw) / 2, top, gw, gh};
}

// Turn second-screen touches into touches on the main window, wherever the
// same part of the picture is shown there.
void forwardSecondScreenTouches(App &app) {
    auto touches = second_screen::takeTouches();
    int bw = 0, bh = 0, ww = 0, wh = 0;
    const auto &from = app.splitBottom ? app.splitBottom : app.mirrorBottom;
    if (touches.empty() || !from || from->w <= 0 || from->h <= 0 || !second_screen::size(&bw, &bh))
        return;
    SDL_GetWindowSizeInPixels(app.window, &ww, &wh);
    const Rect to = app.display.viewport();
    for (const auto &t : touches) {
        const float u = (t.x * bw - from->x) / from->w, v = (t.y * bh - from->y) / from->h;
        SDL_Event e{};
        e.type = t.phase == second_screen::Touch::Down ? SDL_EVENT_FINGER_DOWN
                 : t.phase == second_screen::Touch::Up ? SDL_EVENT_FINGER_UP
                                                       : SDL_EVENT_FINGER_MOTION;
        e.tfinger.fingerID = SDL_FingerID(5000 + t.id);
        e.tfinger.x = (to.x + u * to.w) / float(std::max(1, ww));
        e.tfinger.y = (to.y + v * to.h) / float(std::max(1, wh));
        e.tfinger.pressure = 1;
        e.tfinger.windowID = SDL_GetWindowID(app.window);
        SDL_PushEvent(&e);
    }
}

void reconfigure(App &app, bool notify);

// Reconfigure when the second screen appears, resizes or changes mode.
void trackSecondScreen(App &app) {
    int bw = 0, bh = 0;
    const bool available = second_screen::size(&bw, &bh);
    const std::array<int, 4> key{available, bw, bh, int(dualMode(app))};
#ifndef MINO_STANDALONE_GAME
    app.launcher.setDualScreen(available);
#endif
    if (key == app.secondScreenKey)
        return;
    app.secondScreenKey = key;
    if (app.core && !app.paused && SDL_GL_GetCurrentContext())
        reconfigure(app, true);
}

void drawSecondScreenStats(App &app, int width, int height) {
    // A sliver where the game would be, so the light show and the widget rails
    // use the whole screen.
    const auto &surface = app.display.surface();
    const bool landscapeGame = surface.width > surface.height;
    const Rect sliver = landscapeGame ? Rect{width / 2 - 2, height / 2 - 1, 4, 2}
                                      : Rect{width / 2 - 1, 0, 2, height};
    bool refresh = true;
#ifdef MINO_LIVE_BEZELS
    if (app.display.neonSelected() && app.bezel.available()) {
        app.bezel.setGameplayTexture(app.display.gameplayTexture(), surface.width, surface.height);
        // Only a dot for the light show's centre, so no seam runs down the screen.
        app.bezel.draw(0, width, height, width / 2 - 1, height / 2 - 1, 2, 2, 0, true);
        refresh = app.bezel.refreshedFrame();
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, width, height);
    }
#endif
#ifdef MINO_COLLECTION_TITLE
    if (app.widgetGame)
        app.gameplayWidgets.draw(*app.widgetGame, *app.core, refresh, 0, width, height, sliver.x,
                                 sliver.y, sliver.w, sliver.h, 0);
#else
    (void)refresh;
#endif
}

void presentSecondScreen(App &app, const std::string &capturePath) {
    if (!app.display.graphicsValid())
        return;
    const auto mode = dualMode(app);
    const bool game = gameActive(app);
    second_screen::present([&](int width, int height) {
        glDisable(GL_SCISSOR_TEST);
        glColorMask(1, 1, 1, 1);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        const unsigned texture = app.display.gameplayTexture();
        app.mirrorBottom.reset();
        if (game && app.splitBottom) {
            const auto &r = *app.splitBottom;
            second_screen::drawTextureRect(texture, width, height, r.x, r.y, r.w, r.h);
        } else if (game && mode == DualMode::Stats) {
            drawSecondScreenStats(app, width, height);
        } else if (!game && mode != DualMode::Off && app.display.presentationTurns() == 0) {
            // Menus: mirror the main picture so they can be used by touch here too.
            const Rect view = app.display.viewport();
            const double scale =
                std::min(double(width) / std::max(1, view.w), double(height) / std::max(1, view.h));
            const int w = int(view.w * scale), h = int(view.h * scale);
            app.mirrorBottom = Rect{(width - w) / 2, (height - h) / 2, w, h};
            second_screen::drawTextureRect(texture, width, height, app.mirrorBottom->x,
                                           app.mirrorBottom->y, w, h);
        }
        if (!capturePath.empty()) {
            std::vector<uint8_t> px(size_t(width) * height * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
            for (size_t i = 3; i < px.size(); i += 4)
                px[i] = 255;
            stbi_flip_vertically_on_write(1);
            stbi_write_png(capturePath.c_str(), width, height, 4, px.data(), width * 4);
        }
    });
}

void reconfigure(App &app, bool notify = true) {
    if (!app.core)
        return;
#ifdef MINO_COLLECTION_TITLE
    if (inGameOptions(app)) {
        configureGameOptions(app);
        return;
    }
#endif
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(app.window, &w, &h);
#ifdef MINO_STANDALONE_GAME
    const auto ds = standaloneDisplaySettings();
    const auto native = app.core->nativeFormat();
#else
    DisplaySettings ds = app.settings.display(app.core == &app.launcher ? "global" : app.gameId);
#ifdef MINO_COLLECTION_TITLE
    app.widgetGame.reset();
    if (app.settings.liveWidgetsEnabled(app.gameId)) {
        if (app.gameId == "gridrunner")
            app.widgetGame = WidgetGame::Gridrunner;
        else if (app.gameId == "goatup")
            app.widgetGame = WidgetGame::GoatUp;
        else if (app.gameId == "superoxwars")
            app.widgetGame = WidgetGame::SuperOxWars;
        else if (app.gameId == "fiveaday")
            app.widgetGame = WidgetGame::FiveADay;
        else if (app.gameId == "minos")
            app.widgetGame = WidgetGame::Minos;
        else if (app.gameId == "goatup2")
            app.widgetGame = WidgetGame::GoatUp2;
        else if (app.gameId == "minotron")
            app.widgetGame = WidgetGame::Minotron;
        else if (app.gameId == "deflex")
            app.widgetGame = WidgetGame::Deflex;
        else if (app.gameId == "minorescue")
            app.widgetGame = WidgetGame::MinotaurRescue;
    }
#endif
    if (app.core == &app.launcher || app.gameId == "title") {
        app.launcher.setPortrait(portraitLauncher(ds.orientation, w, h));
        ds = shellDisplaySettings(ds);
        if (app.gameId == "title") {
            ds.backdrop = Backdrop::Colour;
            ds.aspect = AspectMode::Fill;
            ds.matchViewportPixels = true;
        }
    }
    // Old bezel preferences fall back to black; image bezels are no longer offered.
    if (ds.backdrop == Backdrop::Image)
        ds.backdrop = Backdrop::Colour;
    const auto native =
        app.gameId == "title" ? app.launcher.nativeFormat() : app.core->nativeFormat();
#endif
    app.display.setViewOverride(splitView(app, w, h, native, ds));
    const bool formatChanged = native != app.nativeFormat;
    const bool changed =
#ifndef MINO_STANDALONE_GAME
        app.core == &app.launcher ? app.launcher.configureDisplay(app.display, w, h, ds) :
#endif
                                  app.display.configure(w, h, native, ds);
#ifndef MINO_STANDALONE_GAME
    if (!app.display.error().empty()) {
        app.settings.set("global", "screen_mode", "sharp");
        app.settings.save();
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "CRT shader unavailable",
                                 "This graphics device could not run the CRT effect. Original "
                                 "(sharp) has been restored. Details are in the application log.",
                                 app.window);
    }
#endif
    app.nativeFormat = native;
    if (notify && (changed || formatChanged)) {
        app.input.cancelTouches(app.core);
        app.gatePads = true;
        app.core->resize(app.display.surface());
    }
}

#ifdef MINO_COLLECTION_TITLE
void closeGameOptions(App &app) {
    app.input.cancelTouches(&app.launcher);
    app.mapping.cancel();
    app.launcher.closeGameOptions();
    app.input.enableMotion(app.gameMenuMotion);
    app.gameMenuPage = GameMenuPage::Root;
    app.gatePads = true;
}

void closeGameMenu(App &app) {
    if (inGameOptions(app))
        closeGameOptions(app);
    app.gameMenuPage = GameMenuPage::Closed;
    app.muteGameForMenu = false;
    app.gatePads = true;
}

Core *gameMenuInputCore(App &app) {
    return inGameOptions(app) ? &app.launcher : app.core;
}

void gameMenuAction(App &app, InGameMenu::Action action) {
    using Action = InGameMenu::Action;
    if (action == Action::Display || action == Action::Control) {
        if (!configureGameOptions(app))
            return;
        app.gameMenuPage = GameMenuPage::Options;
        app.gameMenuMotion = app.input.motionEnabled();
        app.launcher.openGameOptions(action == Action::Control);
        app.gatePads = true;
    } else if (action == Action::Resume) {
        closeGameMenu(app);
        applyWindow(app);
        applyOrientation(app);
        reconfigure(app);
    } else if (action == Action::Exit) {
        app.returnRequested = true;
    } else if (action == Action::Suspend) {
        SuspendSlots::State state;
        if (app.core->captureSuspendedRun(state) &&
            SuspendSlots(app.savesRoot).save(app.gameId, state))
            app.returnRequested = true;
        else
            app.gameMenu.showSuspendError();
    }
}

void toggleGameMenu(App &app) {
    if (!app.coreReady || app.core == &app.launcher || app.gameId == "title")
        return;
    if (inGameMenu(app)) {
        gameMenuAction(app, InGameMenu::Action::Resume);
        return;
    }
    app.input.cancelTouches(app.core);
    std::array<PadState, kMaxPads> neutral{};
    for (int i = 0; i < kMaxPads; ++i)
        neutral[size_t(i)].connected = app.input.pads()[i].connected;
    app.core->pads(neutral.data(), kMaxPads);
    app.gameMenu.open(app.core->canSuspendRun());
    app.gameMenuPage = GameMenuPage::Root;
    app.muteGameForMenu = true;
    app.gameMenuAxis = 0;
    app.gatePads = true;
}
#endif

void refreshNativeFormat(App &app) {
#ifdef MINO_COLLECTION_TITLE
    if (inGameMenu(app))
        return;
#endif
    if (app.gameId == "title")
        return;
    if (app.core && app.core->nativeFormat() != app.nativeFormat) {
        applyOrientation(app);
        reconfigure(app);
    }
}

#ifdef SDL_PLATFORM_WINDOWS
void toggleFullscreen(App &app) {
    const bool fullscreen = (SDL_GetWindowFlags(app.window) & SDL_WINDOW_FULLSCREEN) != 0;
    if (!fullscreen && !SDL_SetWindowFullscreenMode(app.window, nullptr))
        return;
    if (!SDL_SetWindowFullscreen(app.window, !fullscreen)) {
        SDL_Log("Fullscreen toggle failed: %s", SDL_GetError());
        return;
    }
#ifndef MINO_STANDALONE_GAME
    const std::string mode = fullscreen ? "windowed" : "borderless";
    app.settings.set("global", "window_mode", mode);
    app.settings.save();
    app.appliedWindow = mode + app.settings.get("global", "fullscreen_resolution", "desktop");
#endif
    SDL_SyncWindow(app.window);
    app.input.cancelTouches(app.core);
    app.gatePads = true;
    if (!app.paused && SDL_GL_GetCurrentContext())
        reconfigure(app);
    else
        app.graphicsDirty = true;
}
bool fullscreenShortcut(App &app, const SDL_KeyboardEvent &key) {
    if ((key.key != SDLK_RETURN && key.key != SDLK_KP_ENTER) || !(key.mod & SDL_KMOD_ALT))
        return false;
    if (!key.repeat)
        toggleFullscreen(app);
    return true;
}
#endif

#ifdef MINO_COLLECTION_TITLE
bool startCollectionTitle(App &app) {
    auto title = std::make_unique<CollectionTitle>();
    title->setShellAudio(app.shellAudio);
    title->setShaderCacheDirectory(std::filesystem::path(app.prefDir) / "cache/neon-programs");
    title->setHighQuality(app.settings.neonHighQuality("global"));
#ifdef MINO_LIVE_BEZELS
    app.titleAssessment.reset();
    app.titleSmokeTest = kDesktop && app.settings.get("global", "neon_quality", "").empty() &&
                         app.settings.get("global", "neon_smoke_done", "").empty();
    if (app.titleSmokeTest) {
        app.settings.set("global", "neon_smoke_done", "on");
        app.settings.save();
    }
#endif
    app.coreReady = false;
    app.core = title.get();
    app.gameId = "title";
    reconfigure(app, false);
    if (title->init(app.host, app.display.surface())) {
        title.release();
        app.coreReady = true;
        startShellAudio(app, ShellAudio::Scene::Title);
        return true;
    }
    app.core = &app.launcher;
    app.gameId = "launcher";
    app.coreReady = true;
    reconfigure(app);
    return false;
}
#endif

void setPaused(App &app, bool p) {
    if (p == app.paused || !app.core)
        return;
    if (p) {
        app.paused = true;
        app.gatePads = true;
#ifdef MINO_COLLECTION_TITLE
        app.input.cancelTouches(gameMenuInputCore(app));
#else
        app.input.cancelTouches(app.core);
#endif
        if (app.coreReady) {
#ifdef MINO_COLLECTION_TITLE
            if (!inGameMenu(app))
#endif
                app.core->pause(true);
            app.core->save();
        }
        app.host.flushAchievements();
    } else {
        if (app.coreReady
#ifdef MINO_COLLECTION_TITLE
            && !inGameMenu(app)
#endif
        )
            app.core->pause(false);
    }
    app.paused = p;
}

bool SDLCALL lifecycleWatch(void *userdata, SDL_Event *event) {
    auto &app = *static_cast<App *>(userdata);
    if (event->type == SDL_EVENT_DID_ENTER_FOREGROUND && app.gl &&
        SDL_GL_GetCurrentContext() == app.gl)
        app.graphicsDirty = true;
    // A replacement may reuse the old context handle. Mark it before older
    // queued resize events can touch names from the discarded namespace.
    if (event->type == SDL_EVENT_RENDER_DEVICE_RESET)
        app.graphicsDirty = true;
    // SDL emits this on the rendering thread before detaching Android's EGL
    // context. Polling the queued event happens too late for GPU readback.
    if (event->type == SDL_EVENT_WILL_ENTER_BACKGROUND && app.core &&
        SDL_GL_GetCurrentContext() == app.gl && !app.graphicsCheckpointed) {
        setPaused(app, true);
#ifdef MINO_LIVE_BEZELS
        app.neonTimer.reset();
#endif
        const bool captured = neon::render::NeonDevice::checkpointAllGraphics();
        app.graphicsCheckpointed = true;
        if (!captured)
            SDL_Log("Graphics checkpoint could not capture every texture");
    }
    return true;
}

bool synchronizeGraphics(App &app) {
    auto current = SDL_GL_GetCurrentContext();
    if (!current) {
        if (!SDL_GL_MakeCurrent(app.window, app.gl))
            return false;
        current = SDL_GL_GetCurrentContext();
    }
    if (current != app.gl || (app.graphicsDirty && !app.display.graphicsValid())) {
        SDL_Log("Restoring graphics after context replacement");
        app.gl = current;
        const auto failed = [&]() {
            SDL_Log("Graphics recovery failed: %s", SDL_GetError());
            app.quit = true;
            return false;
        };
        if (!gladLoadGL(reinterpret_cast<GLADloadfunc>(SDL_GL_GetProcAddress)))
            return failed();
        // Drop every stale name before allocating in the new namespace.
        neon::render::NeonDevice::abandonAllGraphics();
#ifdef MINO_COLLECTION_TITLE
        if (app.gameId == "title")
            static_cast<CollectionTitle *>(app.core)->abandonGraphics();
        app.gameplayWidgets.abandonGraphics();
        app.gameMenu.abandonGraphics();
        if (inGameMenu(app))
            closeGameMenu(app);
        if (app.gameOptionsDisplayReady) {
            app.gameOptionsDisplay.abandonGraphics();
            app.gameOptionsDisplayReady = false;
        }
#endif
#ifndef MINO_STANDALONE_GAME
        app.launchTransition.abandonGraphics();
        app.launcher.abandonGraphics();
#endif
#ifdef MINO_LIVE_BEZELS
        app.neonTimer.reset();
        app.bezel.abandonGraphics();
#endif
        app.display.abandonGraphics();
        if (!app.display.init(app.glES))
            return failed();
        reconfigure(app, false);
        // Update backbuffer/scale while target names are zero. The normal
        // resize path would otherwise reallocate restored feedback textures.
        if (app.coreReady)
            app.core->resize(app.display.surface());
        if (!neon::render::NeonDevice::restoreAllGraphics())
            return failed();
#ifndef MINO_STANDALONE_GAME
        if (!app.launcher.restoreGraphics(app.host, app.display.surface()))
            return failed();
#endif
        app.gatePads = true;
    } else if (app.graphicsDirty)
        reconfigure(app);
    app.graphicsDirty = false;
    if (app.graphicsCheckpointed) {
        neon::render::NeonDevice::discardGraphicsCheckpoints();
        app.graphicsCheckpointed = false;
    }
    return true;
}

#ifdef MINO_LIVE_BEZELS
void observeNeonPerformance(App &app, const NeonFrameTimer::Sample &sample) {
    app.bezel.observeFrame(sample.workMs, sample.intervalMs);
#ifdef MINO_COLLECTION_TITLE
    if (app.gameId == "title" && app.titleSmokeTest) {
        app.titleAssessment.observe(sample.workMs, sample.intervalMs);
        if (app.titleAssessment.sampleCount() >= 60)
            app.titleAssessment.finish();
        if (app.titleAssessment.finished()) {
            const bool high = app.titleAssessment.divisor() == 1;
            if (app.settings.get("global", "neon_quality", "").empty()) {
                app.settings.set("global", "neon_quality", high ? "hq" : "lq");
                app.settings.save();
                static_cast<CollectionTitle *>(app.core)->setHighQuality(high);
            }
            app.titleSmokeTest = false;
        }
    }
#endif
}
#endif

enum class ProgressSave { Write, Skip };

void stopGame(App &app, bool keepShellAudio = false, ProgressSave progress = ProgressSave::Write) {
    // The shell callback owns its synth and never reads a core. The game
    // callback must finish before its core or samples can be destroyed.
#ifndef MINO_STANDALONE_GAME
    if (!keepShellAudio || !app.shellAudioStream)
#else
    (void)keepShellAudio;
#endif
        stopAudio(app);
    if (!app.core)
        return;
#ifndef MINO_STANDALONE_GAME
    if (app.core == &app.launcher)
        return;
#endif
    app.input.cancelTouches(app.core);
    if (progress == ProgressSave::Write)
        app.core->save();
    app.host.flushAchievements();
#ifdef MINO_COLLECTION_TITLE
    if (inGameMenu(app))
        closeGameMenu(app);
    app.display.bezelOverlay({});
    if (app.widgetGame)
        app.gameplayWidgets.release();
#endif
#ifdef MINO_LIVE_BEZELS
    app.neonTimer.reset();
    app.bezel.reset();
    app.neonLoadGame.clear();
    app.neonAssessmentDeadline = 0;
#endif
    app.core->shutdown();
    delete app.core;
    app.core = nullptr;
}

#ifndef MINO_STANDALONE_GAME
void showLauncher(App &app, bool entrance = true, ProgressSave progress = ProgressSave::Write) {
    stopGame(app, true, progress);
    app.core = &app.launcher;
    app.coreReady = true;
    app.gameId = "launcher";
    app.returnRequested = false;
    app.gatePads = true;
    app.launcher.returnHome(entrance);
    applyWindow(app);
    applyOrientation(app);
    reconfigure(app);
    // The surface can already have the right dimensions after a failed init.
    app.launcher.resize(app.display.surface());
    SDL_SetWindowTitle(app.window, app.launcher.info().title);
    startShellAudio(app, ShellAudio::Scene::Launcher);
    app.settings.save();
}

void returnToLauncher(App &app) {
    if (app.quit || app.paused || !synchronizeGraphics(app))
        return;
    bool animated = false;
    if (app.coreReady && app.core != &app.launcher && app.gameId != "title") {
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(app.window, &width, &height);
        const auto shell = shellDisplaySettings(app.settings.display("global"));
        app.launcher.setPortrait(portraitLauncher(shell.orientation, width, height));
        app.launcher.returnHome(false);
        if (app.launchTransition.prepare(app.launcher, width, height, shell, app.glES))
            animated = app.launchTransition.playReturn(app.display, app.window, app.quit);
        if (app.quit || app.paused || !synchronizeGraphics(app))
            return;
    }
    showLauncher(app, !animated);
}

enum class RunLaunch { Fresh, Resume, StartNew };

bool startGame(App &app, const std::string &requestedId, bool animate = false,
               const LauncherTransition::FrameObserver &observer = {},
               RunLaunch runLaunch = RunLaunch::Fresh) {
    const CoreEntry *entry = findCore(requestedId);
    if (!entry)
        return false;
    const std::string id = entry->info->id;
    if (entry->info->atlasFile &&
        !bundledGameAvailable(entry->info->assetGameId ? entry->info->assetGameId : id)) {
        app.launcher.selectGame(entry->info->assetGameId ? entry->info->assetGameId : id);
        app.launcher.showMessage(entry->info->title, "Bundled game resources are unavailable.");
        return false;
    }
    if (animate && app.core == &app.launcher) {
        app.shellAudio.play(ShellAudio::Cue::Launch);
        app.shellAudio.setScene(ShellAudio::Scene::Leaving);
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(app.window, &width, &height);
        app.launchTransition.prepare(app.launcher, width, height,
                                     shellDisplaySettings(app.settings.display("global")),
                                     app.glES);
    }
    app.input.cancelTouches(app.core);
    app.gameId = id;
    app.host.achievementGameId =
        entry->info->achievementGameId ? entry->info->achievementGameId : id;
    app.returnRequested = false;
    app.gatePads = true;
    const std::string assetId = entry->info->assetGameId ? entry->info->assetGameId
                                : entry->info->atlasFile ? id
                                                         : "minotron";
    app.host.assetGameId = assetId;
    app.host.saveDirPath =
        app.savesRoot + (entry->info->saveGameId ? entry->info->saveGameId : id) + "/";
    SDL_CreateDirectory(app.host.saveDirPath.c_str());
    app.core = entry->create();
    app.coreReady = false;
    applyOrientation(app);
    reconfigure(app, false);
    int launchWidth = 0, launchHeight = 0;
    SDL_GetWindowSizeInPixels(app.window, &launchWidth, &launchHeight);
    if (app.launchTransition.pending() && id != "gridrunner-classic") {
        app.launchTransition.playArtwork(app.host, app.display, app.window, app.quit, observer);
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(app.window, &width, &height);
        if (width != launchWidth || height != launchHeight)
            reconfigure(app, false);
    }
    while (!synchronizeGraphics(app)) {
        if (app.quit)
            return false;
        // A launch interrupted by Android's surface teardown waits for its
        // replacement before initializing a core into that context.
        SDL_PumpEvents();
        SDL_Event event;
        if (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_EVENT_QUIT, SDL_EVENT_QUIT) > 0) {
            app.quit = true;
            return false;
        }
        SDL_Delay(16);
    }
    app.display.beginFrame();
    if (!app.core->init(app.host, app.display.surface())) {
        app.launchTransition.cancel();
        SDL_Log("core init failed: %s", id.c_str());
        showLauncher(app);
        app.launcher.showMessage("Could not start game",
                                 "Check the bundled game assets and the application log. "
                                 "Re-extract the complete release package if files are missing.");
        return false;
    }
    if (runLaunch == RunLaunch::Resume) {
        using Result = SuspendSlots::RestoreResult;
        const auto result = SuspendSlots(app.savesRoot).restore(id, [&](const auto &state) {
            return !app.quit && !app.paused && app.core->restoreSuspendedRun(state);
        });
        if (result != Result::Restored) {
            app.launchTransition.cancel();
            showLauncher(app, true, ProgressSave::Skip);
            app.launcher.showMessage("Could not resume", result == Result::Missing
                ? "There is no suspended run available."
                : "The suspended run could not be loaded. Try again or start a new game.");
            return false;
        }
    } else if (runLaunch == RunLaunch::StartNew &&
               (app.quit || app.paused || !SuspendSlots(app.savesRoot).discard(id))) {
        app.launchTransition.cancel();
        showLauncher(app, true, ProgressSave::Skip);
        app.launcher.showMessage("Could not start a new game",
                                 "The suspended game is still available. Please try again.");
        return false;
    }
    app.coreReady = true;
    if (app.paused)
        app.core->pause(true);
    // Classic has no independent loading image. Its actual direct-title render
    // is the destination; no new screenshot asset or invented loading screen.
    if (app.launchTransition.pending()) {
        app.display.beginFrame();
        app.core->frame(0);
#ifdef MINO_LIVE_BEZELS
        const bool classicAssessment =
            id == "gridrunner-classic" && app.display.liveBackgroundRequested();
        auto lastNeon = std::make_shared<Uint64>(SDL_GetTicksNS());
        Uint64 lastSample = *lastNeon;
        if (classicAssessment) {
            app.bezel.update(id, {}, 0, !app.settings.neonHighQuality(id));
            app.bezel.beginCadenceAssessment();
            app.display.backgroundPass([&app, id, lastNeon](unsigned f, int w, int h, int x, int y,
                                                            int vw, int vh, int turns) {
                const auto now = SDL_GetTicksNS();
                const double elapsed = double(now - *lastNeon) / 1e9;
                *lastNeon = now;
                app.bezel.update(id, {}, elapsed, !app.settings.neonHighQuality(id));
                app.bezel.setGameplayTexture(app.display.gameplayTexture(),
                                             app.display.surface().width,
                                             app.display.surface().height);
                return app.bezel.draw(f, w, h, x, y, vw, vh, turns, true);
            });
        }
        app.launchTransition.playRendered(app.display, app.window, app.quit, [&](float progress) {
            if (classicAssessment) {
                const auto now = SDL_GetTicksNS();
                app.bezel.observeFrame(0, double(now - lastSample) / 1e6);
                lastSample = now;
            }
            if (observer)
                observer(progress);
        });
        if (classicAssessment)
            app.host.startupPresentationFinished();
#else
        app.launchTransition.playRendered(app.display, app.window, app.quit, observer);
#endif
        int width = 0, height = 0;
        SDL_GetWindowSizeInPixels(app.window, &width, &height);
        if (width != launchWidth || height != launchHeight)
            reconfigure(app);
    }
    app.settings.set("global", "last_game",
                     entry->info->assetGameId ? entry->info->assetGameId : id);
    app.settings.save();
    SDL_SetWindowTitle(app.window, entry->info->title);
    stopAudio(app);
    startAudio(app);
    return true;
}

#else
bool startGame(App &app, const std::string &id) {
    const auto *entry = findCore(id);
    if (!entry)
        return false;
    app.gameId = id;
    app.returnRequested = false;
    app.gatePads = true;
    app.coreReady = false;
    app.host.assetGameId = entry->info->assetGameId ? entry->info->assetGameId : id;
    app.host.achievementGameId =
        entry->info->achievementGameId ? entry->info->achievementGameId : id;
    app.host.saveDirPath =
        app.savesRoot + (entry->info->saveGameId ? entry->info->saveGameId : id) + "/";
    SDL_CreateDirectory(app.host.saveDirPath.c_str());
    if (!app.core)
        app.core = entry->create();
    applyOrientation(app);
    reconfigure(app, false);
    app.display.beginFrame();
    if (!app.core->init(app.host, app.display.surface()))
        return false;
    app.coreReady = true;
    SDL_SetWindowTitle(app.window, entry->info->title);
    startAudio(app);
    return true;
}
#endif

bool saveScreenshot(App &app, const char *path) {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(app.window, &w, &h);
    std::vector<uint8_t> px(size_t(w) * h * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    // The window ignores alpha; the PNG must too (else viewers show the
    // feedback's low-alpha areas as white).
    for (size_t i = 3; i < px.size(); i += 4)
        px[i] = 255;
    stbi_flip_vertically_on_write(1);
    return stbi_write_png(path, w, h, 4, px.data(), w * 4) != 0;
}

} // namespace

#ifndef MINOTAUR_SHELL_TEST
int main(int argc, char **argv) {
    App app;
    app.host.app = &app;

    std::string gameArg, screenshot, dataDirArg;
#ifdef MINO_STANDALONE_GAME
    gameArg = MINO_STANDALONE_GAME;
#endif
    std::vector<std::string> overrides;
    int shotFrames = 120, winW = 960, winH = 720;
    bool preferES = false, list = false;
    struct InjectedTouch {
        float x, y;
        int start, frames;
    };
    std::vector<InjectedTouch> injectTouches;
    struct InjectedPad {
        float x = 0, y = 0;
        unsigned buttons = 0;
        int start = 5, frames = 1;
    };
    std::vector<InjectedPad> injectPads;
#ifdef MINO_COLLECTION_TITLE
    std::vector<std::pair<int, int>> injectView;
#endif
#ifdef SDL_PLATFORM_ANDROID
    preferES = true;
#endif
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--version") {
            SDL_Log("OpenMinotaur %s", kReleaseVersion);
            return 0;
        } else if (a == "--game")
            gameArg = next();
        else if (a == "--data-dir") {
            dataDirArg = next();
            if (dataDirArg.empty() || dataDirArg[0] == '-') {
                SDL_Log("--data-dir requires a directory path");
                return 1;
            }
        } else if (a == "--gles")
            preferES = true;
        else if (a == "--screenshot")
            screenshot = next();
        else if (a == "--frames")
            shotFrames = SDL_atoi(next().c_str());
        else if (a == "--set") {
#ifdef MINO_STANDALONE_GAME
            SDL_Log("Standalone games use fixed presentation and input defaults");
            return 1;
#else
            overrides.push_back(next());
#endif
        } else if (a == "--list")
            list = true;
        else if (a == "--window")
            SDL_sscanf(next().c_str(), "%dx%d", &winW, &winH);
#ifdef MINO_COLLECTION_TITLE
        else if (a == "--inject-view") {
            int start = 0, frames = 1;
            if (SDL_sscanf(next().c_str(), "%d+%d", &start, &frames) < 1 || start < 0 || frames < 1)
                return 1;
            injectView.emplace_back(start, frames);
        }
#endif
        else if (a == "--inject-motion") {
            const auto value = next();
            char trailing = 0;
            MotionState motion;
            motion.available = true;
            if (std::sscanf(value.c_str(), "%lf,%lf,%lf%c", &motion.x, &motion.y, &motion.z,
                            &trailing) != 3 ||
                !std::isfinite(motion.x) || !std::isfinite(motion.y) || !std::isfinite(motion.z)) {
                SDL_Log("--inject-motion requires three finite gravity values x,y,z");
                return 1;
            }
            app.host.injectMotion = true;
            app.host.injectedMotion = motion;
            SDL_Log("TEST MODE: simulated accelerometer %.3f,%.3f,%.3f g", motion.x, motion.y,
                    motion.z);
        } else if (a == "--inject-pad") {
            InjectedPad p;
            const std::string v = next();
            SDL_sscanf(v.c_str(), "%f,%f,%u", &p.x, &p.y, &p.buttons);
            const auto at = v.find('@');
            if (at != std::string::npos)
                SDL_sscanf(v.c_str() + at + 1, "%d+%d", &p.start, &p.frames);
            injectPads.push_back(p);
        } else if (a == "--inject-touch") { // testing: "nx,ny[@frame[+frames]]", 0..1 window coords
            InjectedTouch t{0, 0, 5, -1};
            std::string v = next();
            SDL_sscanf(v.c_str(), "%f,%f", &t.x, &t.y);
            size_t at = v.find('@');
            if (at != std::string::npos)
                SDL_sscanf(v.c_str() + at + 1, "%d+%d", &t.start, &t.frames);
            injectTouches.push_back(t);
        }
    }

    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1"); // back arrives as SDLK_AC_BACK
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        SDL_Log("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }

    std::string prefDir = dataDirArg;
    if (prefDir.empty()) {
#ifdef MINO_STANDALONE_GAME
        char *pref = SDL_GetPrefPath("OpenMinotaur", MINO_STANDALONE_GAME);
#else
        char *pref = SDL_GetPrefPath("minotaur-engine", "fork");
#endif
        prefDir = pref ? pref : "./fork-data/";
        SDL_free(pref);
    }
    if (prefDir.back() != '/' && prefDir.back() != '\\')
        prefDir += '/';
    if (!SDL_CreateDirectory(prefDir.c_str())) {
        SDL_Log("Cannot create data directory %s: %s", prefDir.c_str(), SDL_GetError());
        SDL_Quit();
        return 1;
    }
    const std::string savesRoot = prefDir + "saves/";
    SDL_CreateDirectory(savesRoot.c_str());
    app.prefDir = prefDir;
#ifdef MINO_LIVE_BEZELS
    app.bezel.setShaderCacheDirectory(std::filesystem::path(prefDir) / "cache/neon-programs");
#endif
    app.savesRoot = savesRoot;
    app.host.achievementPath = prefDir + "achievements.txt";
    if (!app.host.achievements.load(app.host.achievementPath))
        SDL_Log("Achievement file unreadable or unsupported; preserving it without overwrite.");
#ifndef MINO_STANDALONE_GAME
#ifdef SDL_PLATFORM_ANDROID
    {
        auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
        jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (env && activity) {
            jclass cls = env->GetObjectClass(activity);
            jmethodID method = env->GetMethodID(cls, "usesPortableDisplayDefaults", "()Z");
            bool portable = method && env->CallBooleanMethod(activity, method) == JNI_TRUE;
            if (env->ExceptionCheck()) {
                env->ExceptionClear();
                portable = false;
            }
            app.settings.useNativeOrientationDefault(portable);
            env->DeleteLocalRef(cls);
            env->DeleteLocalRef(activity);
        }
    }
#endif
    app.settings.load(prefDir + "settings.ini");
#ifdef SDL_PLATFORM_ANDROID
    // Remember the first-launch choice so rotation or pad changes do not reset it.
    if (app.settings.get("global", "orientation", "").empty()) {
        app.settings.set("global", "orientation",
                         app.settings.display("global").orientation == Orientation::BestFit
                             ? "bestfit"
                             : "landscape");
        app.settings.save();
    }
#endif
    for (auto &o : overrides) { // --set [section.]key=value, applied for this run
        size_t eq = o.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = o.substr(0, eq), section = "global";
        size_t dot = key.find('.');
        if (dot != std::string::npos) {
            section = key.substr(0, dot);
            key = key.substr(dot + 1);
        }
        app.settings.set(section, key, o.substr(eq + 1));
    }

#endif
    if (list) {
        SDL_Log("data folder: %s", prefDir.c_str());
#ifdef MINO_STANDALONE_GAME
        SDL_Log("standalone: %s", MINO_STANDALONE_GAME);
#else
        int count = 0;
        const auto *cores = coreRegistry(&count);
        for (int i = 0; i < count; ++i)
            SDL_Log("game: %s", cores[i].info->id);
#endif
        SDL_Quit();
        return 0;
    }

    // Normal startup always opens iOX; --game remains a direct testing path.
    if (!gameArg.empty() && gameArg != "launcher" && !findCore(gameArg)) {
        SDL_Log("unknown game id '%s'", gameArg.c_str());
        SDL_Quit();
        return 1;
    }
#ifdef MINO_STANDALONE_GAME
    const auto *standalone = findCore(gameArg);
    if (!standalone) {
        SDL_Quit();
        return 1;
    }
    app.core = standalone->create();
    app.gameId = gameArg;
#else
    app.core = &app.launcher;
    app.gameId = "launcher";
#endif
    applyOrientation(app);

    SDL_WindowFlags flags =
        SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifdef SDL_PLATFORM_ANDROID
    flags |= SDL_WINDOW_FULLSCREEN;
#endif
    app.window = SDL_CreateWindow(app.core->info().title, winW, winH, flags);
    if (!app.window || !createContext(app, preferES))
        return 1;
    SDL_GL_SetSwapInterval(1);
    second_screen::initDesktop(app.window);

    if (!app.display.init(app.glES))
        return 1;
    app.input.init();
#ifndef MINO_STANDALONE_GAME
    loadMappings(app);
    enumerateResolutions(app);
    refreshOptions(app);
    applyWindow(app);
    app.launcher.setPaths(prefDir);
#ifdef MINO_COLLECTION_TITLE
    app.launcher.setVectorMenu(app.gameMenu);
#endif
    app.launcher.setSuspendedRunLookup([&app](const std::string &id) {
        return SuspendSlots(app.savesRoot).exists(id);
    });
    app.launcher.setShellAudio(app.shellAudio);
    applyShellAudioMode(app);
    app.launcher.setAchievements(app.host.achievements);
    app.launcher.selectGame(app.settings.get("global", "last_game", "minorescue"));
    reconfigure(app, false);
    if (!app.launcher.init(app.host, app.display.surface())) {
        SDL_Log("launcher init failed");
        app.input.shutdown();
        app.display.shutdown();
        SDL_GL_DestroyContext(app.gl);
        SDL_DestroyWindow(app.window);
        SDL_Quit();
        return 1;
    }
    app.coreReady = true;
#endif
    int exitCode = 0;
#ifdef MINO_STANDALONE_GAME
    if (!startGame(app, gameArg)) {
        SDL_Log("Standalone game initialization failed");
        app.quit = true;
        exitCode = 1;
    }
#else
    if (!gameArg.empty() && gameArg != "launcher" && !app.launcher.offerSuspendedGame(gameArg) &&
        !startGame(app, gameArg) && !screenshot.empty()) {
        app.quit = true;
        exitCode = 1;
    }
#endif

#ifdef MINO_COLLECTION_TITLE
    if (gameArg.empty() && !app.quit)
        startCollectionTitle(app);
#endif
#ifndef MINO_STANDALONE_GAME
    if (!app.quit && app.core == &app.launcher)
        startShellAudio(app, ShellAudio::Scene::Launcher);
#endif
    Uint64 last = SDL_GetTicksNS();
    SDL_AddEventWatch(lifecycleWatch, &app);
    int frameCount = 0;
#if defined(SDL_PLATFORM_ANDROID) && defined(MINO_LIVE_BEZELS)
    SubmissionPacer submissionPacer;
#endif
    while (!app.quit) {
#if defined(SDL_PLATFORM_ANDROID) && defined(MINO_LIVE_BEZELS)
        // Limit submission before polling input so visible Neon stays on a
        // steady 60-Hz schedule without accumulating catch-up frames.
        if (!app.paused && app.display.liveBackgroundRequested() && app.bezel.available() &&
            !app.bezel.assessingCadence()) {
            if (const auto delay = submissionPacer.remaining(SDL_GetTicksNS(), 16666667ull))
                SDL_DelayPrecise(delay);
            submissionPacer.started(SDL_GetTicksNS());
        } else
            submissionPacer.reset();
#endif

        if (app.returnRequested && !app.paused && SDL_GL_GetCurrentContext()) {
#ifdef MINO_STANDALONE_GAME
            app.quit = true;
            break;
#else
            returnToLauncher(app);
            if (app.quit)
                break;
#endif
        }
        refreshNativeFormat(app);
        app.input.setTouchEnabled(
#ifdef MINO_COLLECTION_TITLE
            inGameMenu(app) ||
#endif
                !gameInputSettings(app).disableTouch || app.input.connectedPads() == 0,
#ifdef MINO_COLLECTION_TITLE
            gameMenuInputCore(app));
#else
            app.core);
#endif
        trackSecondScreen(app);
        forwardSecondScreenTouches(app);
        for (size_t k = 0; k < injectTouches.size(); k++) { // synthetic fingers for --inject-touch
            const InjectedTouch &t = injectTouches[k];
            bool down = frameCount == t.start,
                 up = t.frames >= 0 && frameCount == t.start + t.frames;
            if (!down && !up)
                continue;
            SDL_Event f{};
            f.type = down ? SDL_EVENT_FINGER_DOWN : SDL_EVENT_FINGER_UP;
            f.tfinger.fingerID = SDL_FingerID(1000 + k);
            f.tfinger.x = t.x;
            f.tfinger.y = t.y;
            f.tfinger.windowID = SDL_GetWindowID(app.window);
            SDL_PushEvent(&f);
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (SDL_GL_GetCurrentContext() &&
                (SDL_GL_GetCurrentContext() != app.gl ||
                 (app.graphicsDirty && !app.display.graphicsValid()))) {
                if (!synchronizeGraphics(app)) {
                    app.quit = true;
                    exitCode = 1;
                    break;
                }
            }
            if (!app.paused && SDL_GL_GetCurrentContext())
                refreshNativeFormat(app);
            switch (e.type) {
            case SDL_EVENT_QUIT:
                app.quit = true;
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_RESIZED:
                if (!app.paused && SDL_GL_GetCurrentContext())
                    reconfigure(app);
                else
                    app.graphicsDirty = true;
                break;
            case SDL_EVENT_WILL_ENTER_BACKGROUND:
            case SDL_EVENT_WINDOW_MINIMIZED:
                setPaused(app, true);
                break;
            case SDL_EVENT_DID_ENTER_FOREGROUND:
            case SDL_EVENT_WINDOW_RESTORED:
                app.graphicsDirty = true;
                last = SDL_GetTicksNS();
                setPaused(app, false);
                break;
            case SDL_EVENT_RENDER_DEVICE_RESET:
                app.graphicsDirty = true;
                if (!synchronizeGraphics(app)) {
                    app.quit = true;
                    exitCode = 1;
                }
                break;
            case SDL_EVENT_KEY_DOWN:
#ifdef MINO_COLLECTION_TITLE
                if (!app.paused && !app.returnRequested && !e.key.repeat && e.key.key == SDLK_F1 &&
                    app.core != &app.launcher && app.gameId != "title") {
                    toggleGameMenu(app);
                    break;
                }
#endif
#ifdef SDL_PLATFORM_WINDOWS
                if (fullscreenShortcut(app, e.key))
                    break;
#endif
                if (app.paused || app.returnRequested)
                    break;
#ifndef MINO_STANDALONE_GAME
                if (app.mapping.active()) {
                    if (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK) {
                        app.mapping.cancel();
                        app.launcher.mappingFinished(
                            "Mapping cancelled. Previous controls retained.");
                        app.gatePads = true;
                    }
                    break;
                }
#endif
#ifdef MINO_COLLECTION_TITLE
                if (inGameMenu(app)) {
                    if (e.key.repeat)
                        break;
                    const auto key = e.key.key;
                    const bool back = key == SDLK_ESCAPE || key == SDLK_AC_BACK || key == SDLK_B;
                    const bool select = key == SDLK_RETURN || key == SDLK_SPACE || key == SDLK_A;
                    if (inGameOptions(app))
                        app.launcher.key(key == SDLK_LEFT    ? -1
                                         : key == SDLK_RIGHT ? 1
                                                             : 0,
                                         key == SDLK_UP     ? -1
                                         : key == SDLK_DOWN ? 1
                                                            : 0,
                                         select, back);
                    else if (back)
                        gameMenuAction(app, InGameMenu::Action::Resume);
                    else if (select)
                        gameMenuAction(app, app.gameMenu.selected());
                    else if (key == SDLK_UP || key == SDLK_DOWN)
                        app.gameMenu.move(key == SDLK_UP ? -1 : 1);
                    break;
                }
#endif
                if (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_AC_BACK) {
                    if (!e.key.repeat && !app.core->back())
                        app.returnRequested = true;
                } else if (app.gameId == "title" && !e.key.repeat &&
                           (e.key.key == SDLK_RETURN || e.key.key == SDLK_SPACE ||
                            e.key.key == SDLK_A)) {
                    app.core->back();
                }
#ifndef MINO_STANDALONE_GAME
                else if (app.core == &app.launcher) {
                    app.launcher.key(e.key.key == SDLK_LEFT    ? -1
                                     : e.key.key == SDLK_RIGHT ? 1
                                                               : 0,
                                     e.key.key == SDLK_UP     ? -1
                                     : e.key.key == SDLK_DOWN ? 1
                                                              : 0,
                                     !e.key.repeat &&
                                         (e.key.key == SDLK_RETURN || e.key.key == SDLK_SPACE ||
                                          e.key.key == SDLK_A),
                                     !e.key.repeat && e.key.key == SDLK_B);
                }
#endif
                break;
            default:
#ifdef MINO_COLLECTION_TITLE
                if (!app.paused && !app.returnRequested && inGameMenu(app)) {
                    if (inGameOptions(app)) {
                        app.input.handleEvent(e, app.window, app.gameOptionsDisplay, &app.launcher);
                    } else {
                        if (e.type == SDL_EVENT_FINGER_DOWN ||
                            (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                             e.button.button == SDL_BUTTON_LEFT &&
                             e.button.which != SDL_TOUCH_MOUSEID)) {
                            int w = 0, h = 0;
                            SDL_GetWindowSize(app.window, &w, &h);
                            if (w > 0 && h > 0) {
                                const bool finger = e.type == SDL_EVENT_FINGER_DOWN;
                                const double x = finger ? e.tfinger.x : e.button.x / w;
                                const double y = finger ? e.tfinger.y : e.button.y / h;
                                gameMenuAction(app, app.gameMenu.touch(x, y, w, h));
                            }
                        }
                        app.input.handleEvent(e, app.window, app.display, nullptr);
                    }
                    break;
                }
#endif
                if (!app.paused && !app.returnRequested)
                    app.input.handleEvent(e, app.window, app.display, app.core);
                else if (e.type == SDL_EVENT_GAMEPAD_ADDED || e.type == SDL_EVENT_GAMEPAD_REMOVED)
                    app.input.handleEvent(e, app.window, app.display, nullptr);
                break;
            }
        }

#ifndef MINO_STANDALONE_GAME
        if (app.returnRequested) {
            returnToLauncher(app);
            if (app.quit)
                break;
        }
#else
        if (app.returnRequested) {
            app.quit = true;
            break;
        }
#endif
        Uint64 now = SDL_GetTicksNS();
        double dt = double(now - last) / 1e9;
        last = now;
        if (app.paused) {
            SDL_Delay(50);
            continue;
        }
        if (!synchronizeGraphics(app)) {
            SDL_Delay(16);
            continue;
        }

        const auto inputSettings = gameInputSettings(app);
        app.input.updatePads(inputSettings.deadzone);
#ifndef MINO_STANDALONE_GAME
        refreshOptions(app);
        if (app.mapping.active()) {
            app.mapping.update(app.input.physical(app.mapping.player()));
            app.launcher.mappingProgress(app.mapping.step(), app.mapping.waitingForRelease());
            if (app.mapping.complete()) {
                app.settings.set("global", "mapping" + std::to_string(app.mapping.player() + 1),
                                 app.mapping.mapping().encode());
                app.settings.save();
                loadMappings(app);
                app.mapping.cancel();
                app.launcher.mappingFinished("Controller mapping saved.");
                app.gatePads = true;
            } else if (!app.mapping.active()) {
                app.launcher.mappingFinished(
                    "Mapping cancelled or controller disconnected. Previous controls retained.");
                app.gatePads = true;
            }
        }
#endif
        std::array<PadState, kMaxPads> neutral{};
        std::array<PadState, kMaxPads> nativePads{};
        bool held = false;
        for (int i = 0; i < kMaxPads; ++i) {
            const PadState &p = app.input.pads()[i];
            neutral[size_t(i)].connected = p.connected;
#ifdef MINO_STANDALONE_GAME
            nativePads[size_t(i)] = p;
#else
            nativePads[size_t(i)] = inputSettings.rotateControls && app.core != &app.launcher
                                        ? app.display.nativePad(p)
                                        : p;
#endif
            held |= p.connected && (p.buttons || std::abs(p.lx) > 0.25f || std::abs(p.ly) > 0.25f ||
                                    std::abs(p.rx) > 0.25f || std::abs(p.ry) > 0.25f ||
                                    p.lt > 0.25f || p.rt > 0.25f);
        }
        if (!injectPads.empty()) {
            // Explicit test mode replaces physical pads for reproducibility;
            // dispatch still crosses the normal Core::pads direct-input API.
            nativePads.fill({});
            neutral.fill({});
            held = false;
            auto &p = nativePads[0];
            p.connected = true;
            for (const auto &event : injectPads)
                if (frameCount >= event.start && frameCount < event.start + event.frames) {
                    p.lx = event.x;
                    p.ly = event.y;
                    p.buttons |= event.buttons;
                    if (frameCount == event.start)
                        p.pressed |= event.buttons;
                }
            held = p.buttons || std::abs(p.lx) > .25f || std::abs(p.ly) > .25f;
            neutral[0].connected = true;
        }
        if (app.gatePads && !held)
            app.gatePads = false;
        const bool blockPads = app.gatePads || app.mapping.active();
#ifdef MINO_COLLECTION_TITLE
        bool viewDown = false;
        if (injectView.empty()) {
            for (int i = 0; i < kMaxPads; ++i) {
                const auto &pad = app.input.physical(i);
                viewDown |= pad.connected && pad.buttons[SDL_GAMEPAD_BUTTON_BACK];
            }
        } else {
            for (auto [start, frames] : injectView)
                viewDown |= frameCount >= start && frameCount - start < frames;
        }
        const bool toggled = viewDown && !app.viewHeld && !app.mapping.active() &&
                             app.core != &app.launcher && app.gameId != "title";
        app.viewHeld = viewDown;
        const auto *menuPads = injectPads.empty() ? app.input.pads() : nativePads.data();
        if (toggled) {
            toggleGameMenu(app);
            dt = 0;
        } else if (app.gameMenuPage == GameMenuPage::Root && !blockPads) {
            int axis = 0;
            bool accept = false, back = false;
            for (int i = 0; i < kMaxPads; ++i) {
                const auto &p = menuPads[i];
                if (!p.connected)
                    continue;
                if (p.buttons & PAD_UP || p.ly < -.45f)
                    axis = -1;
                else if (p.buttons & PAD_DOWN || p.ly > .45f)
                    axis = 1;
                accept |= (p.pressed & PAD_SOUTH) != 0;
                back |= (p.pressed & (PAD_EAST | PAD_BACK)) != 0;
            }
            if (axis && axis != app.gameMenuAxis)
                app.gameMenu.move(axis);
            app.gameMenuAxis = axis;
            if (back)
                gameMenuAction(app, InGameMenu::Action::Resume);
            else if (accept)
                gameMenuAction(app, app.gameMenu.selected());
        } else if (inGameOptions(app)) {
            app.launcher.pads(blockPads ? neutral.data() : menuPads, kMaxPads);
        } else if (!inGameMenu(app)) {
            app.core->pads(blockPads ? neutral.data() : nativePads.data(), kMaxPads);
        }
        if (app.returnRequested)
            continue;
#else
        app.core->pads(blockPads ? neutral.data() : nativePads.data(), kMaxPads);
#endif
        refreshNativeFormat(app);

#ifndef MINO_STANDALONE_GAME
        if (app.core == &app.launcher
#ifdef MINO_COLLECTION_TITLE
            || inGameOptions(app)
#endif
        ) {
            const auto request = app.launcher.takeRequest();
            if (request.action == Launcher::Action::Launch ||
                request.action == Launcher::Action::ResumeRun ||
                request.action == Launcher::Action::StartNewRun) {
                auto choice = RunLaunch::Fresh;
                if (request.action == Launcher::Action::ResumeRun)
                    choice = RunLaunch::Resume;
                else if (request.action == Launcher::Action::StartNewRun)
                    choice = RunLaunch::StartNew;
                startGame(app, request.gameId, choice != RunLaunch::Resume, {}, choice);
                last = SDL_GetTicksNS();
                dt = 1.0 / 60; // Transition/loading is not simulation catch-up.
            } else if (request.action == Launcher::Action::Quit)
                app.quit = true;
            else if (request.action == Launcher::Action::SettingsChanged) {
                applyShellAudioMode(app);
#ifdef MINO_COLLECTION_TITLE
                if (!inGameOptions(app)) {
#endif
                    app.input.cancelTouches(app.core);
                    app.gatePads = true;
                    applyWindow(app);
                    applyOrientation(app);
                    reconfigure(app);
#ifdef MINO_COLLECTION_TITLE
                }
#endif
            } else if (request.action == Launcher::Action::Remap) {
                int player = SDL_atoi(request.gameId.c_str());
                if (player >= 0 && player < kMaxPads && app.input.physical(player).connected)
                    app.mapping.begin(player);
                else
                    app.launcher.mappingFinished(
                        "Connect a controller in that player's slot and try again.");
                app.gatePads = true;
            } else if (request.action == Launcher::Action::CancelRemap) {
                app.mapping.cancel();
                app.launcher.mappingFinished("Mapping cancelled. Previous controls retained.");
                app.gatePads = true;
            } else if (request.action == Launcher::Action::CalibrateTilt) {
                app.input.cancelTouches(app.core);
                app.gatePads = true;
                if (app.input.enableMotion(true))
                    app.launcher.beginTiltCalibration();
                else
                    app.launcher.showMessage("Tilt Calibration",
                                             "No accelerometer is available on this device.");
            } else if (request.action == Launcher::Action::ConfirmTilt) {
                const bool ok = app.input.calibrateTilt();
                app.input.enableMotion(false);
                if (ok) {
                    app.settings.set("global", "tilt_neutral", app.input.tiltCalibration());
                    app.settings.save();
                }
                app.gatePads = true;
                app.launcher.showMessage(
                    "Tilt Calibration",
                    ok ? "Neutral position saved for all games."
                       : "Could not read steady gravity. Hold the device still and try again.");
            } else if (request.action == Launcher::Action::CancelTilt) {
                app.input.enableMotion(false);
                app.gatePads = true;
            } else if (request.action == Launcher::Action::ResetMapping) {
                for (int i = 1; i <= kMaxPads; ++i)
                    app.settings.set("global", "mapping" + std::to_string(i), "");
                app.settings.save();
                loadMappings(app);
                app.gatePads = true;
                app.launcher.showMessage("Controller mapping",
                                         "All controller mappings restored to default.");
            } else if (request.action == Launcher::Action::Donate) {
                app.input.cancelTouches(app.core);
                app.launcher.pause(true);
                app.gatePads = true;
                if (!SDL_OpenURL(kDonationUrl))
                    app.launcher.showMessage("Open donation page", std::string("Please visit ") +
                                                                       kDonationUrl +
                                                                       " in a web browser.");
            }
        }
#endif
#ifdef MINO_COLLECTION_TITLE
        if (inGameOptions(app) && !app.launcher.gameOptionsOpen())
            closeGameOptions(app);
#endif
        if (app.quit)
            break;
        if (!synchronizeGraphics(app)) {
            SDL_Delay(16);
            continue;
        }
        Uint64 titleFramePeriod = 0;
#ifdef MINO_COLLECTION_TITLE
        if (app.gameId == "title" && screenshot.empty())
            titleFramePeriod = static_cast<CollectionTitle *>(app.core)->framePeriodNs();
#endif
        const Uint64 titleFrameStart = titleFramePeriod ? SDL_GetTicksNS() : 0;
#ifdef MINO_LIVE_BEZELS
        if (app.bezel.assessingCadence() && app.neonAssessmentDeadline &&
            SDL_GetTicksNS() >= app.neonAssessmentDeadline)
            app.host.startupPresentationFinished();
        const bool timedNeon =
            screenshot.empty() &&
#ifdef MINO_COLLECTION_TITLE
            !inGameMenu(app) &&
#endif
            (app.bezel.assessingCadence() || (app.gameId == "title" && app.titleSmokeTest));
        if (timedNeon)
            app.neonTimer.begin(dt);
        else
            app.neonTimer.reset();
#endif
        const double frameTime = screenshot.empty() ? dt : 1.0 / 60.0;
#ifdef MINO_COLLECTION_TITLE
        if (inGameMenu(app)) {
            if (inGameOptions(app)) {
                app.gameOptionsDisplay.beginFrame();
                app.launcher.frame(frameTime);
                app.gameOptionsDisplay.present();
            } else {
                app.display.present();
                int width = 0, height = 0;
                SDL_GetWindowSizeInPixels(app.window, &width, &height);
                if (!app.gameMenu.draw(width, height))
                    closeGameMenu(app);
            }
        } else {
#endif
            app.display.beginFrame();
            app.core->frame(frameTime);
#ifdef MINO_LIVE_BEZELS
            if (app.display.neonSelected() &&
                (app.display.liveBackgroundRequested() || app.bezel.available())) {
                auto state = app.core->presentationState();
                state.values["audio.level"] = double(app.audioLevel.value());
                app.bezel.update(app.gameId, std::move(state), frameTime,
                                 !app.settings.neonHighQuality(app.gameId));
                if (!app.display.liveBackgroundRequested())
                    app.bezel.discardPendingFrame();
            } else
                app.bezel.update("", {}, 0, false);
            const bool statsBelow = statsOnSecondScreen(app);
            if (statsBelow)
                app.display.backgroundPass({});
            else
                app.display.backgroundPass(
                    [&](unsigned f, int w, int h, int x, int y, int vw, int vh, int turns) {
                        app.bezel.setGameplayTexture(app.display.gameplayTexture(),
                                                     app.display.surface().width,
                                                     app.display.surface().height);
                        return app.bezel.draw(f, w, h, x, y, vw, vh, turns, true);
                    });
#endif
#ifdef MINO_COLLECTION_TITLE
            if (app.widgetGame && !statsOnSecondScreen(app))
                app.display.bezelOverlay(
                    [&](unsigned f, int w, int h, int x, int y, int vw, int vh, int turns) {
                        bool refresh = true;
#ifdef MINO_LIVE_BEZELS
                        if (app.display.liveBackgroundRequested() && app.bezel.available())
                            refresh = app.bezel.refreshedFrame();
#endif
                        return app.gameplayWidgets.draw(*app.widgetGame, *app.core, refresh, f, w,
                                                        h, x, y, vw, vh, turns);
                    });
            else
                app.display.bezelOverlay({});
#endif
            app.display.present();
#ifdef MINO_COLLECTION_TITLE
        }
#endif
#ifdef MINO_COLLECTION_TITLE
        if (app.gameId == "title") {
            auto &title = static_cast<CollectionTitle &>(*app.core);
            if (title.handoffActive())
                title.presentHandoff(app.launcher, app.display,
                                     shellDisplaySettings(app.settings.display("global")));
        }
#endif
#ifdef MINO_LIVE_BEZELS
        if (timedNeon) {
            if (auto sample = app.neonTimer.end())
                observeNeonPerformance(app, *sample);
        }
#endif
        if (app.host.achievementWritePending)
            app.host.flushAchievements();

        ++frameCount;
        if (!screenshot.empty() && frameCount >= shotFrames) {
            SDL_Log(saveScreenshot(app, screenshot.c_str()) ? "screenshot written: %s"
                                                            : "screenshot failed: %s",
                    screenshot.c_str());
            app.quit = true;
        }
        presentSecondScreen(app, !screenshot.empty() && app.quit && frameCount >= shotFrames
                                     ? screenshot + ".second.png"
                                     : std::string());
        SDL_GL_SwapWindow(app.window);
        if (titleFramePeriod) {
            const Uint64 spent = SDL_GetTicksNS() - titleFrameStart;
            if (spent < titleFramePeriod)
                SDL_DelayPrecise(titleFramePeriod - spent);
        }
    }

    SDL_RemoveEventWatch(lifecycleWatch, &app);
#ifndef MINO_STANDALONE_GAME
    app.launchTransition.cancel();
#endif
    stopGame(app);
#ifndef MINO_STANDALONE_GAME
    app.launcher.shutdown();
#endif
    app.core = nullptr;
#ifndef MINO_STANDALONE_GAME
    app.settings.save();
#endif
    app.input.shutdown();
#ifdef MINO_COLLECTION_TITLE
    app.gameMenu.release();
    if (app.gameOptionsDisplayReady)
        app.gameOptionsDisplay.shutdown();
#endif
    app.display.shutdown();
    second_screen::shutdownDesktop();
    SDL_GL_DestroyContext(app.gl);
    SDL_DestroyWindow(app.window);
    SDL_Quit();
    return exitCode;
}
#endif
