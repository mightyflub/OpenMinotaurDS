// Second built-in display (for example the AYN Thor's lower screen) on Android.
// The Java side (SecondScreen.java) owns a Presentation window there; this
// module renders into its surface with the app's current GL context and
// collects its touches. Everything here is a no-op on other platforms or when
// no second display is present.
#pragma once
#include <functional>
#include <vector>

namespace mino::second_screen {

struct Touch {
    enum Phase { Down, Move, Up } phase;
    int id;
    float x, y; // 0..1 across the second screen
};

// True while the second display has a surface to draw into.
bool available();

// Makes the second surface current with the app's GL context, calls draw with
// its size in pixels (default framebuffer bound, viewport set), presents it and
// restores the main window's surface. Returns false when nothing was drawn.
bool present(const std::function<void(int width, int height)> &draw);

// Touches received on the second display since the last call.
std::vector<Touch> takeTouches();

// Draws a texture scaled to fit (letterboxed) inside width x height.
// The texture is drawn as a framebuffer colour attachment (origin bottom-left).
void drawTextureFit(unsigned texture, int textureW, int textureH, int width, int height);

} // namespace mino::second_screen
